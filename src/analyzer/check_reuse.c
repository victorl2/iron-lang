/* check_reuse.c: see check_reuse.h. */
#include "analyzer/check_reuse.h"

#include "analyzer/borrow_cache.h"
#include "analyzer/stdlib_reach.h"
#include "cli/version.h"
#include "hir/stdlib_origin.h"
#include "parser/decl_text.h"
#include "util/os.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef _WIN32
#include <unistd.h>
extern char **environ;
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

#include "util/io_record.h"   /* last: what is read here is recorded */

/* The table and the compiler's identity change only how much of a check is
 * done again, never what it reports, so the kept result of the whole command
 * does not depend on them: those calls are the plain ones, `(fopen)` and
 * `(stat)`. The files an argument names and `iron.toml` are recorded like
 * any other input (digest_file). */

/* Bump when a pass that is left out, or the key, changes meaning in a way
 * the compiler's own identity does not show (it is in the key as well). */
#define REUSE_FORMAT 1u
#define REUSE_FILE   "check-v1.bin"
static const char k_magic[] = "IRCHKRU1";

enum { NOT_KEPT = 0, RUNS, HELD, HELD_WITH_TASK, HELD_BUT_RUN, TOLD };

typedef struct { const Iron_Node *decl; Iron_Digest key; bool task; } Candidate;

static _Thread_local struct {
    int              argc;
    char           **argv;
    bool             open, active, verify, trace;
    char             path[PATH_MAX];
    char             dir[PATH_MAX];
    Iron_Digest      config;
    Iron_Digest     *kept;        /* malloc, sorted: the table as read */
    size_t           kept_count;
    Candidate       *all;         /* stb_ds: every function that has a key */
    int              held, wrong;
    const Iron_Node *current;
    int              mark;        /* diags->attempts when `current` started */
    int              begin_attempts;
    bool             quiet;       /* the passes reported nothing at all */
    bool             slices, any_task;
} S;

/* The parts of the key by name, for `ironc_reuse_mutant`, a compiler only the
 * tests use: IRON_CHECK_REUSE_LEAVE_OUT=<part> makes its keys without one,
 * and tests/integration/check_reuse_parts.py has to see a report go missing.
 * In every other compiler each part is always there. */
#ifdef IRON_CHECK_REUSE_MUTANT
static const char *g_left_out;
#define IN_KEY(part) (!g_left_out || strcmp(g_left_out, (part)) != 0)
#else
#define IN_KEY(part) true
#endif

/* ── The key's constant part ─────────────────────────────────────────────── */

void iron_check_reuse_command(int argc, char **argv) {
    S.argc = argc;
    S.argv = argv;
}

static bool set_to(const char *name, const char *value) {
    const char *e = getenv(name);
    return e && strcmp(e, value) == 0;
}

#ifndef _WIN32
static bool digest_file(Iron_Digest *d, const char *path) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        iron_digest_word(d, 0);
        return false;
    }
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char buf[16384];
    size_t n;
    iron_digest_word(d, 1);
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) iron_digest_bytes(d, buf, n);
    bool ok = !ferror(f);
    fclose(f);
    return ok;
}

static bool digest_compiler(Iron_Digest *d) {
    char exe[PATH_MAX];
#ifdef __APPLE__
    uint32_t size = sizeof(exe);
    if (_NSGetExecutablePath(exe, &size) != 0) return false;
#else
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return false;
    exe[n] = '\0';
#endif
    struct stat st;
    if ((stat)(exe, &st) != 0) return false;
    iron_digest_str(d, exe);
    iron_digest_word(d, (uint64_t)st.st_size);
    iron_digest_word(d, (uint64_t)st.st_ino);
    iron_digest_word(d, (uint64_t)st.st_mtime);
    iron_digest_word(d, (uint64_t)st.st_ctime);
#ifdef __APPLE__
    iron_digest_word(d, (uint64_t)st.st_mtimespec.tv_nsec);
    iron_digest_word(d, (uint64_t)st.st_ctimespec.tv_nsec);
#else
    iron_digest_word(d, (uint64_t)st.st_mtim.tv_nsec);
    iron_digest_word(d, (uint64_t)st.st_ctim.tv_nsec);
#endif
    return true;
}
#endif

bool iron_check_reuse_compiler(Iron_Digest *compiler) {
#ifdef _WIN32
    (void)compiler;
    return false;
#else
    Iron_Digest d = iron_digest_start(REUSE_FORMAT);
    iron_digest_str(&d, IRON_VERSION_STRING);
    if (!digest_compiler(&d)) return false;
    *compiler = iron_digest_end(d);
    return true;
#endif
}

/* False when something the key has to name cannot be named. */
static bool make_config(const char *source_path, const char *library, size_t library_len) {
#ifdef _WIN32
    (void)source_path; (void)library; (void)library_len;
    return false;   /* no identity of the compiler yet */
#else
    Iron_Digest d = iron_digest_start(REUSE_FORMAT);
    iron_digest_word(&d, iron_borrow_cache_rules_version());
    iron_digest_str(&d, IRON_VERSION_STRING);
    if (IN_KEY("compiler") && !digest_compiler(&d)) return false;
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd))) return false;
    if (IN_KEY("directory")) iron_digest_str(&d, cwd);
    for (int i = 1; i < S.argc; i++) {
        const char *a = S.argv[i];
        /* Where the caches are does not change what is reported. */
        if (strncmp(a, "--borrow-cache-dir=", 19) == 0 ||
            strncmp(a, "--result-cache-dir=", 19) == 0)
            continue;
        if (IN_KEY("arguments")) iron_digest_str(&d, a);
        /* A file an argument names (a contract, a ratchet), by content; the
         * program itself is what the rest of the key is about. */
        const char *value = strrchr(a, '=');
        if (IN_KEY("argument files") && a[0] == '-' && value && value[1] &&
            strcmp(value + 1, source_path) != 0)
            digest_file(&d, value + 1);
        if (IN_KEY("manifest") && strcmp(a, "--package-root") == 0 && i + 1 < S.argc) {
            char toml[PATH_MAX];
            if (snprintf(toml, sizeof(toml), "%s/iron.toml", S.argv[i + 1]) >= (int)sizeof(toml))
                return false;
            digest_file(&d, toml);
        }
    }
    Iron_Digest vars = { 0, 0 };
    for (char **e = environ; *e; e++) {
        if (strncmp(*e, "IRON_", 5) != 0 || strncmp(*e, "IRON_CHECK_REUSE", 16) == 0 ||
            strncmp(*e, "IRON_CHECK_IFACES", 17) == 0)
            continue;
        Iron_Digest v = iron_digest_start(4);
        iron_digest_str(&v, *e);
        if (IN_KEY("environment")) iron_digest_add(&vars, iron_digest_end(v));
    }
    iron_digest_word(&d, vars.a);
    iron_digest_word(&d, vars.b);
    if (IN_KEY("library")) iron_digest_bytes(&d, library, library_len);
    S.config = iron_digest_end(d);
    return true;
#endif
}

/* ── The table ───────────────────────────────────────────────────────────── */

static int by_key(const void *x, const void *y) {
    const Iron_Digest *a = (const Iron_Digest *)x, *b = (const Iron_Digest *)y;
    if (a->a != b->a) return a->a < b->a ? -1 : 1;
    if (a->b != b->b) return a->b < b->b ? -1 : 1;
    return 0;
}

static uint64_t table_sum(const Iron_Digest *keys, size_t n) {
    Iron_Digest d = iron_digest_start(REUSE_FORMAT);
    for (size_t i = 0; i < n; i++) {
        iron_digest_word(&d, keys[i].a);
        iron_digest_word(&d, keys[i].b);
    }
    return iron_digest_end(d).a;
}

typedef struct { char magic[8]; uint64_t count, sum; } Header;

/* A table that is missing, cut short, damaged or not in order is empty. */
static void table_load(void) {
    FILE *f = (fopen)(S.path, "rb");
    if (!f) return;
    Header h;
    Iron_Digest *keys = NULL;
    bool ok = fread(&h, sizeof(h), 1, f) == 1 && memcmp(h.magic, k_magic, 8) == 0 &&
              h.count > 0 && h.count < (1u << 26);
    if (ok) {
        keys = (Iron_Digest *)malloc((size_t)h.count * sizeof(*keys));
        ok = keys && fread(keys, sizeof(*keys), (size_t)h.count, f) == (size_t)h.count &&
             fgetc(f) == EOF && table_sum(keys, (size_t)h.count) == h.sum;
        for (size_t i = 1; ok && i < (size_t)h.count; i++) ok = by_key(&keys[i - 1], &keys[i]) < 0;
    }
    fclose(f);
    if (!ok) { free(keys); return; }
    S.kept = keys;
    S.kept_count = (size_t)h.count;
}

static bool table_has(Iron_Digest key) {
    size_t lo = 0, hi = S.kept_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = by_key(&S.kept[mid], &key);
        if (c == 0) return true;
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return false;
}

/* Written whole to a file of its own and renamed: a check that runs at the
 * same time reads one complete table or the other. */
static void table_save(const Iron_Digest *keys, size_t n) {
#ifndef _WIN32
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.XXXXXX", S.path) >= (int)sizeof(tmp)) return;
    iron_borrow_cache_make_dir(S.dir);
    int fd = mkstemp(tmp);
    if (fd < 0) return;
    FILE *f = fdopen(fd, "wb");
    if (!f) { close(fd); (void)remove(tmp); return; }
    Header h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, k_magic, 8);
    h.count = n;
    h.sum = table_sum(keys, n);
    bool ok = fwrite(&h, sizeof(h), 1, f) == 1 && fwrite(keys, sizeof(*keys), n, f) == n;
    if (fclose(f) != 0) ok = false;
    if (!ok || rename(tmp, S.path) != 0) (void)remove(tmp);
#else
    (void)keys; (void)n;
#endif
}

/* ── One check ───────────────────────────────────────────────────────────── */

static uint8_t *state_of(const Iron_Node *d) {
    if (!d) return NULL;
    if (d->kind == IRON_NODE_FUNC_DECL) return &((Iron_FuncDecl *)d)->reuse;
    if (d->kind == IRON_NODE_METHOD_DECL) return &((Iron_MethodDecl *)d)->reuse;
    return NULL;
}

static const char *name_of(const Iron_Node *d) {
    const char *name = d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->name
                                                      : ((const Iron_MethodDecl *)d)->method_name;
    return name ? name : "?";
}

void iron_check_reuse_open(const char *source_path, const char *source, size_t library_len) {
#ifdef IRON_CHECK_REUSE_MUTANT
    g_left_out = getenv("IRON_CHECK_REUSE_LEAVE_OUT");
#endif
    S.open = S.active = false;
    S.wrong = S.held = 0;
    S.current = NULL;
    const char *dir = iron_borrow_cache_config_dir();
    if (!dir || set_to("IRON_CHECK_REUSE", "off")) return;
    if (snprintf(S.dir, sizeof(S.dir), "%s", dir) >= (int)sizeof(S.dir) ||
        snprintf(S.path, sizeof(S.path), "%s/%s", dir, REUSE_FILE) >= (int)sizeof(S.path) ||
        !make_config(source_path, source, library_len))
        return;
    S.verify = set_to("IRON_CHECK_REUSE", "verify");
    S.trace = getenv("IRON_CHECK_REUSE_TRACE") != NULL;
    S.open = true;
}

void iron_check_reuse_slices(bool on) {
    S.slices = on;
    iron_origin_set_slice(on);
}
bool iron_check_reuse_any_task(void) { return S.any_task; }

bool iron_check_reuse_config(Iron_Digest *config, const char **dir, int *argc, char ***argv) {
    if (!S.open) return false;
    *config = S.config;
    *dir = S.dir;
    *argc = S.argc;
    *argv = S.argv;
    return true;
}

bool iron_check_reuse_wanted(void) { return S.open; }
bool iron_check_reuse_active(void) { return S.active; }

/* A name of the program: the declarations of it, and what adds to it. */
typedef struct {
    uint64_t hash;
    int      vertex;      /* + 1 for the library's view of it */
    bool     used, by_library, by_program;   /* a function, type or global of it */
} Name;

typedef struct {
    Name   *names;        /* open addressing */
    size_t  mask;
    /* Edges, by vertex: from[v] .. from[v + 1] of `to`. */
    int    *from, *to;
    int     vertices;
} Graph;

static Name *find(Graph *g, uint64_t h, bool add) {
    for (size_t i = (size_t)(h * 0x9e3779b97f4a7c15ull >> 20) & g->mask;; i = (i + 1) & g->mask) {
        Name *n = &g->names[i];
        if (n->used && n->hash == h) return n;
        if (n->used) continue;
        if (!add) return NULL;
        n->used = true;
        n->hash = h;
        n->vertex = -1;
        return n;
    }
}

static void *zeroed(size_t n, size_t size) {
    void *p = calloc(n ? n : 1, size);
    if (!p) iron_oom_abort("check_reuse.c");
    return p;
}

/* Is the declaration the library's own? What a generic of the library was
 * made into for the program is not. */
typedef struct { Iron_DeclText *t; bool library; } Text;

/* `pass` 0 counts the edges into from[v + 1], 1 writes them. */
static void edge(Graph *g, int pass, int *fill, int v, int to) {
    if (pass == 0) g->from[v + 1]++;
    else g->to[fill[v]++] = to;
}

/* A digest for each vertex of all it leads to, by Tarjan's algorithm
 * without recursion: components come out callees first, so a component's
 * digest is that of its members and of the finished ones they lead to. */
typedef struct { Iron_Digest d; bool task; } Reach;

static void reach_all(const Graph *g, const Iron_Digest *own, const bool *task, Reach *out) {
    int n = g->vertices;
    int *index = (int *)zeroed((size_t)n, sizeof(int)), *low = (int *)zeroed((size_t)n, sizeof(int));
    int *next = (int *)zeroed((size_t)n, sizeof(int)), *comp = (int *)zeroed((size_t)n, sizeof(int));
    int *stack = (int *)zeroed((size_t)n, sizeof(int)), *walk = (int *)zeroed((size_t)n, sizeof(int));
    int count = 0, top = 0, comps = 0;
    for (int root = 0; root < n; root++) {
        if (index[root]) continue;
        int depth = 0;
        walk[depth++] = root;
        index[root] = low[root] = ++count;
        next[root] = g->from[root];
        stack[top++] = root;
        while (depth > 0) {
            int v = walk[depth - 1];
            if (next[v] < g->from[v + 1]) {
                int w = g->to[next[v]++];
                if (!index[w]) {
                    index[w] = low[w] = ++count;
                    next[w] = g->from[w];
                    stack[top++] = w;
                    walk[depth++] = w;
                } else if (!comp[w] && index[w] < low[v]) {
                    low[v] = index[w];
                }
                continue;
            }
            depth--;
            if (depth > 0 && low[v] < low[walk[depth - 1]]) low[walk[depth - 1]] = low[v];
            if (low[v] != index[v]) continue;
            int first = top;
            do comp[stack[--first]] = comps + 1; while (stack[first] != v);
            Iron_Digest members = { 0, 0 }, beyond = { 0, 0 };
            bool any = false;
            for (int i = first; i < top; i++) {
                int m = stack[i];
                iron_digest_add(&members, own[m]);
                any = any || task[m];
                for (int e = g->from[m]; e < g->from[m + 1]; e++) {
                    int w = g->to[e];
                    if (comp[w] == comps + 1) continue;
                    iron_digest_add(&beyond, out[w].d);
                    any = any || out[w].task;
                }
            }
            Iron_Digest d = iron_digest_start(2);
            iron_digest_word(&d, members.a);
            iron_digest_word(&d, members.b);
            iron_digest_word(&d, beyond.a);
            iron_digest_word(&d, beyond.b);
            d = iron_digest_end(d);
            for (int i = first; i < top; i++) {
                out[stack[i]].d = d;
                out[stack[i]].task = any;
            }
            top = first;
            comps++;
        }
    }
    free(index); free(low); free(next); free(comp); free(stack); free(walk);
}

/* False: which files are the library's is not known. */
static bool make_keys(Iron_Program *program) {
    int texts = 0;
    size_t declared = 0;
    for (Iron_DeclText *t = program->texts; t; t = t->next) {
        texts++;
        declared += (size_t)(t->declare_count + t->member_count + t->adds_to_count);
    }
    Text *all = (Text *)zeroed((size_t)texts, sizeof(*all));
    const char *file = NULL;
    int kind = 0, n = 0;
    for (Iron_DeclText *t = program->texts; t; t = t->next, n++) {
        if (n == 0 || t->file != file) {
            file = t->file;
            kind = iron_stdlib_origin_classify(file);
        }
        if (kind < 0) { free(all); return false; }
        t->index = n;
        all[n].t = t;
        all[n].library = kind == 1 && !t->is_instance;
    }

    Graph g;
    memset(&g, 0, sizeof(g));
    size_t cap = 64;
    while (cap < declared * 2) cap *= 2;
    g.names = (Name *)zeroed(cap, sizeof(Name));
    g.mask = cap - 1;
    g.vertices = texts;
    /* Two declarations of one name are told apart by their order, which
     * decides which of them a lookup finds. (Caution: they are an error,
     * E0201, and a program with an error adds nothing to the table.) */
    Iron_Digest *own = (Iron_Digest *)zeroed((size_t)texts + 2 * declared, sizeof(*own));
    bool *task = (bool *)zeroed((size_t)texts + 2 * declared, sizeof(bool));
    int *times = (int *)zeroed(cap, sizeof(int));
    for (int i = 0; i < texts; i++) {
        const Iron_DeclText *t = all[i].t;
        if (IN_KEY("text")) own[i] = t->own;
        task[i] = t->has_task;
        const uint64_t *lists[3] = { t->declares, t->members, t->adds_to };
        int counts[3] = { t->declare_count, t->member_count, t->adds_to_count };
        for (int l = 0; l < 3; l++) {
            for (int k = 0; k < counts[l]; k++) {
                Name *name = find(&g, lists[l][k], true);
                if (name->vertex < 0) {
                    name->vertex = g.vertices;
                    for (int s = 0; s < 2; s++) {
                        Iron_Digest d = iron_digest_start(5 + (uint64_t)s);
                        iron_digest_word(&d, name->hash);
                        own[g.vertices++] = iron_digest_end(d);
                    }
                }
                if (l != 0 || t->is_instance) continue;
                if (all[i].library) name->by_library = true;
                else name->by_program = true;
                int time = times[name - g.names]++;
                if (time > 0 && IN_KEY("order")) {
                    iron_digest_word(&own[i], lists[l][k]);
                    iron_digest_word(&own[i], (uint64_t)time);
                }
            }
        }
    }
    free(times);

    /* A text leads to every name it uses, a name to what declares it and
     * what adds to it. The library was written without the program: a word
     * of it means a declaration of the library, and it reaches the program
     * only through what is added to its own types and interfaces.
     *
     * The name of a method does not lead to those of the library's types.
     * What has such a method is of a type that is written somewhere on the
     * way (a parameter, a field, what a function returns), and the type leads
     * to all its methods; where it is not, the value is a literal, whose
     * methods are the same in every check, and what the program adds to them
     * is in every key. Otherwise `len` or `get` would lead to every type that
     * has one, the channels among them, and most functions to a task. A
     * method of every list is found by its name alone. */
    g.from = (int *)zeroed((size_t)g.vertices + 1, sizeof(int));
    int *fill = NULL;
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            for (int v = 0; v < g.vertices; v++) g.from[v + 1] += g.from[v];
            g.to = (int *)zeroed((size_t)g.from[g.vertices], sizeof(int));
            fill = (int *)zeroed((size_t)g.vertices, sizeof(int));
            memcpy(fill, g.from, sizeof(int) * (size_t)g.vertices);
        }
        for (int i = 0; i < texts; i++) {
            const Iron_DeclText *t = all[i].t;
            bool lib = all[i].library;
            for (int k = 0; k < t->use_count; k++) {
                const Name *name = find(&g, t->uses[k], false);
                if (name && IN_KEY("names")) edge(&g, pass, fill, i, name->vertex + (lib ? 1 : 0));
            }
            /* (Caution: nothing can be added to a generic type, and the
             * text of an instance is that of its template.) */
            const Name *of = t->is_instance ? find(&g, t->of, false) : NULL;
            if (of && IN_KEY("template")) edge(&g, pass, fill, i, of->vertex);
            for (int l = 0; l < 2; l++) {
                if (!(l == 0 ? IN_KEY("declared") : IN_KEY("members"))) continue;
                if (l == 1 && lib && !t->is_extension) continue;
                const uint64_t *list = l == 0 ? t->declares : t->members;
                int count = l == 0 ? t->declare_count : t->member_count;
                for (int k = 0; k < count; k++) {
                    int v = find(&g, list[k], false)->vertex;
                    edge(&g, pass, fill, v, i);
                    if (lib) edge(&g, pass, fill, v + 1, i);
                }
            }
            for (int k = 0; IN_KEY("added") && k < t->adds_to_count; k++) {
                int v = find(&g, t->adds_to[k], false)->vertex;
                edge(&g, pass, fill, v, i);
                if (IN_KEY("library patches")) edge(&g, pass, fill, v + 1, i);
            }
        }
    }
    free(fill);
    Reach *reach = (Reach *)zeroed((size_t)g.vertices, sizeof(*reach));
    reach_all(&g, own, task, reach);

    /* What applies to a function that does not name it, and the program.
     *   - `drop` and `copy` blocks: the end of a function value may run any.
     *   - What the program adds to a type or interface of the library, a
     *     method of every list included: a literal has a type that is written
     *     nowhere.
     *   - A declaration with a name of the library, which the library's own
     *     text may then mean. A stub is all of this kind: what its library's
     *     hidden blocks change stands under a function no program can name.
     *   - Imports: which modules the program has. */
    Iron_Digest unnamed = { 0, 0 }, whole = { 0, 0 };
    for (int i = 0; i < texts; i++) {
        const Iron_DeclText *t = all[i].t;
        /* What a stub says of its library holds for every program that has
         * it: some of it stands under functions no program can name. */
        bool stub = iron_origin_is_library_stub(t->file);
        if (all[i].library && !stub) continue;
        iron_digest_add(&whole, own[i]);
        bool in = (t->is_import && IN_KEY("imports")) || (t->has_block && IN_KEY("blocks"));
        for (int k = 0; !in && !t->is_instance && k < t->adds_to_count; k++)
            in = !find(&g, t->adds_to[k], false)->by_program && IN_KEY("library patches");
        for (int k = 0; !in && !t->is_instance && k < t->declare_count; k++)
            in = find(&g, t->declares[k], false)->by_library && IN_KEY("library names");
        if (in && IN_KEY("unnamed")) iron_digest_add(&unnamed, reach[i].d);
    }

    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        uint8_t *state = state_of(d);
        if (!state) continue;
        const Iron_DeclText *t = d->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)d)->text
                                                                : ((Iron_MethodDecl *)d)->text;
        int part = d->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)d)->text_part
                                                  : ((Iron_MethodDecl *)d)->text_part;
        *state = NOT_KEPT;
        if (!t) continue;
        const Reach *r = &reach[t->index];
        Iron_Digest k = iron_digest_start(3);
        iron_digest_word(&k, S.config.a);
        iron_digest_word(&k, S.config.b);
        iron_digest_word(&k, own[t->index].a);
        iron_digest_word(&k, own[t->index].b);
        iron_digest_word(&k, r->d.a);
        iron_digest_word(&k, r->d.b);
        iron_digest_word(&k, unnamed.a);
        iron_digest_word(&k, unnamed.b);
        /* Which function of the text it is: one object has many. (That the
         * body was set aside is caution: only the library's are, and these
         * passes report nothing there.) */
        iron_digest_word(&k, (IN_KEY("part") ? (uint64_t)part << 2 : 0u) |
                                 (IN_KEY("elided") && iron_decl_body_elided(d) ? 2u : 0u) |
                                 (r->task ? 1u : 0u));
        if (r->task && IN_KEY("program")) {
            iron_digest_word(&k, whole.a);
            iron_digest_word(&k, whole.b);
        }
        Candidate c = { d, iron_digest_end(k), r->task };
        arrput(S.all, c);
    }
    if (S.trace) {
        int tasks = 0;
        for (int i = 0; i < texts; i++) tasks += reach[i].task ? 1 : 0;
        fprintf(stderr, "check-reuse: %d texts, %d edges, %d lead to a task\n", texts,
                g.from[g.vertices], tasks);
    }
    free(reach); free(g.from); free(g.to); free(g.names); free(own); free(task); free(all);
    return true;
}

static void forget(void) {
    arrfree(S.all);
    S.all = NULL;
    free(S.kept);
    S.kept = NULL;
    S.kept_count = 0;
    S.active = false;
    S.current = NULL;
    S.held = 0;
}

void iron_check_reuse_begin(Iron_Program *program, const Iron_DiagList *diags) {
    forget();
    S.any_task = true;
    if (!S.open || !program || !program->texts) return;
    int bodies = 0;
    for (int i = 0; i < program->decl_count; i++)
        if (state_of(program->decls[i]) && !iron_decl_body_elided(program->decls[i])) bodies++;
    if ((!S.slices && bodies < iron_borrow_cache_min_funcs()) || !make_keys(program)) return;
    S.any_task = false;
    for (ptrdiff_t i = 0; i < arrlen(S.all) && !S.any_task; i++)
        S.any_task = S.all[i].task &&
                     iron_stdlib_origin_classify(S.all[i].decl->span.filename) != 1;
    if (S.slices) {
        /* Every function is looked at, and no other table is asked. */
        arrfree(S.all);
        S.all = NULL;
        S.active = true;
        return;
    }
    table_load();
    for (ptrdiff_t i = 0; i < arrlen(S.all); i++) {
        bool has = table_has(S.all[i].key);
        *state_of(S.all[i].decl) = !has           ? RUNS
                                    : S.verify      ? HELD_BUT_RUN
                                    : S.all[i].task ? HELD_WITH_TASK
                                                    : HELD;
        S.held += has ? 1 : 0;
    }
    S.begin_attempts = diags->attempts;
    S.active = true;
    /* IRON_CHECK_REUSE_TRACE=names: which of the program's are looked at. */
    for (ptrdiff_t i = 0; set_to("IRON_CHECK_REUSE_TRACE", "names") && i < arrlen(S.all); i++) {
        const Iron_Node *d = S.all[i].decl;
        if (*state_of(d) == RUNS && iron_stdlib_origin_classify(d->span.filename) != 1)
            fprintf(stderr, "check-reuse: again %s%s\n", name_of(d), S.all[i].task ? " (task)" : "");
    }
    if (S.trace)
        fprintf(stderr, "check-reuse: %d functions, %d left out\n", (int)arrlen(S.all), S.held);
}

void iron_check_reuse_told(const Iron_Node *decl) {
    uint8_t *state = S.active ? state_of(decl) : NULL;
    if (!state || *state == NOT_KEPT) return;
    if (*state == HELD_BUT_RUN) {
        fprintf(stderr, "check-reuse: WRONG: `%s` (%s:%u) would have been left out\n",
                name_of(decl), decl->span.filename ? decl->span.filename : "?",
                decl->span.line);
        S.wrong++;
    }
    if (IN_KEY("told")) *state = TOLD;
}

bool iron_check_reuse_held(const Iron_Node *decl) {
    const uint8_t *state = S.active ? state_of(decl) : NULL;
    return state && (*state == HELD || *state == HELD_WITH_TASK);
}

static bool enter(const Iron_Node *decl, const Iron_DiagList *diags, bool with_task) {
    if (!S.active) return false;
    if (S.current && diags->attempts != S.mark) iron_check_reuse_told(S.current);
    S.current = NULL;
    if (!decl) return false;
    if (iron_check_reuse_held(decl) && (with_task || *state_of(decl) == HELD)) return true;
    if (state_of(decl)) {
        S.current = decl;
        S.mark = diags->attempts;
    }
    return false;
}

bool iron_check_reuse_skip(const Iron_Node *decl, const Iron_DiagList *diags) {
    return enter(decl, diags, true);
}

bool iron_check_reuse_skip_taskless(const Iron_Node *decl, const Iron_DiagList *diags) {
    return enter(decl, diags, false);
}

void iron_check_reuse_end(const Iron_DiagList *diags) {
    if (!S.active) return;
    (void)iron_check_reuse_skip(NULL, diags);
    S.quiet = diags->attempts == S.begin_attempts;
}

bool iron_check_reuse_close(const Iron_DiagList *diags) {
    /* (Not after an error is caution: what an error elsewhere kept a pass
     * from reporting about a function is in the key of that function.) */
    if (S.active && (diags->error_count == 0 || !IN_KEY("errors"))) {
        Iron_Digest *now = NULL;   /* stb_ds: good for this program */
        bool fresh = false;
        for (ptrdiff_t i = 0; i < arrlen(S.all); i++) {
            const Iron_Node *d = S.all[i].decl;
            uint8_t state = *state_of(d);
            const Iron_DeclText *t = d->kind == IRON_NODE_FUNC_DECL
                                         ? ((const Iron_FuncDecl *)d)->text
                                         : ((const Iron_MethodDecl *)d)->text;
            if (state == NOT_KEPT || state == TOLD) continue;
            /* Two instances of one generic report at one place, and the
             * second report is dropped as a repeat of the first. (Caution:
             * `attempts` counts the dropped one too.) */
            if (state == RUNS && t->is_instance && !S.quiet && IN_KEY("instances")) continue;
            fresh = fresh || state == RUNS;
            arrput(now, S.all[i].key);
        }
        if (fresh) {
            /* The keys of earlier states of the program stay while they are
             * few: an edit is often undone. */
            size_t mine = (size_t)arrlen(now);
            if (S.kept_count <= 3 * mine + 4096)
                for (size_t i = 0; i < S.kept_count; i++) arrput(now, S.kept[i]);
            qsort(now, (size_t)arrlen(now), sizeof(*now), by_key);
            size_t n = 0;
            for (size_t i = 0; i < (size_t)arrlen(now); i++)
                if (n == 0 || by_key(&now[n - 1], &now[i]) != 0) now[n++] = now[i];
            table_save(now, n);
        }
        arrfree(now);
    }
    bool ok = S.wrong == 0;
    forget();
    S.open = false;
    S.wrong = 0;
    return ok;
}
