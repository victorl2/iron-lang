/* check_ifaces.c: see check_ifaces.h. */
#include "analyzer/check_ifaces.h"
#include "analyzer/borrow_cache.h"
#include "analyzer/borrow_handles.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/check_reuse.h"
#include "analyzer/effects.h"
#include "analyzer/global_order.h"
#include "analyzer/resolve.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "parser/decl_text.h"
#include "parser/printer.h"
#include "vendor/stb_ds.h"

#ifndef _WIN32

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The kept interfaces change only how much of a check is done again, never
 * what it reports, so the kept result of a whole command does not depend on
 * them: this file does not record what it reads (util/io_record.h). */

#define IFACES_FORMAT 1u
#define IFACES_FILE   "ifaces-v1.bin"
static const char k_magic[8] = { 'I', 'R', 'I', 'F', 'A', 'C', 'E', '4' };

/* What an entry or a file is. */
enum {
    UNNAMED = 1,   /* applies to code that does not name it */
    INIT    = 16,  /* of a file: the initializer of a global runs or reads it */
    CLOSURE = 32,  /* of a file: a closure in it owns a value with a block */
    MAIN    = 64,  /* of a file: `main` is in it */
    HANDLES = 128  /* of a file: what is in it makes the facts about handles matter */
};

/* The kept file, in memory as it is on disk. */
typedef struct {
    char        magic[8];
    uint64_t    sum;            /* of all that follows */
    Iron_Digest compiler, config;
    uint32_t    files, entries, words, bytes;
    uint32_t    handles, unused;      /* were the facts about handles inferred? */
} Header;
typedef struct {
    Iron_Digest text;
    uint64_t    modules;              /* it names something of (iron_module_bit) */
    uint32_t    path, path_len;       /* in the bytes */
    uint32_t    entry, entry_count;
    uint32_t    word, word_count;     /* every word of the file */
    uint32_t    flags, size;
    uint32_t    import, import_len;   /* the names it imports, a space after each */
} File;
typedef struct {
    uint32_t    file, flags;
    uint32_t    text, text_len;       /* in the bytes */
    uint32_t    word, word_count;     /* of the interface's text */
    uint32_t    name, name_count;     /* what it declares and adds to */
} Entry;
typedef struct {
    const Header   *h;                /* malloc; the rest points into it */
    const File     *files;
    const Entry    *entries;
    const uint64_t *words;
    const char     *bytes;
} Store;

/* The same, while it is made. */
typedef struct {
    File     *files;                  /* all stb_ds */
    Entry    *entries;
    uint64_t *words;
    char     *bytes;
} Maker;

/* A file of the program being checked. */
typedef struct {
    const char *path;                 /* in the source; path_len long */
    size_t      path_len;
    const char *marker, *text, *end;  /* the marker's line, and the file */
    Iron_Digest digest;
    int         old;                  /* in the store, or -1 */
    int         made;                 /* in the maker, or -1 */
    bool        in;                   /* in full in the slice */
} Now;

typedef struct { uint64_t key; int value; } NameAt;

static _Thread_local struct {
    bool         open, sliced, clean, verify, trace;
    bool         expected, found;     /* the imports are asked for; `now` is known */
    char         path[PATH_MAX], dir[PATH_MAX];
    Iron_Digest  compiler, config;
    const char  *source;
    size_t       len, library;
    Now         *now;                 /* stb_ds */
    Store        old;
    Maker        made;                /* of the files in the slice */
    NameAt      *dirty;               /* stb_ds: names whose meaning changed */
    char        *slice;               /* stb_ds */
    int          rounds, wrong, errors;
    unsigned     library_handles;     /* iron_borrow_handles_of, of the library */
    bool         handles;             /* the answer for the program of `made` */
} S;

/* What a slice stands on by name, for `ironc_reuse_mutant`, a compiler only
 * the tests use: with IRON_CHECK_IFACES_LEAVE_OUT=<part> it does without one,
 * and tests/integration/check_ifaces_parts.py has to see a slice go wrong. In
 * every other compiler each part is always there. */
#ifdef IRON_CHECK_REUSE_MUTANT
static bool stands_on(const char *part) {
    const char *out = getenv("IRON_CHECK_IFACES_LEAVE_OUT");
    return !out || strcmp(out, part) != 0;
}
#define ON(part) stands_on(part)
#else
#define ON(part) true
#endif

static void *grown(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) iron_oom_abort("check_ifaces.c");
    return q;
}

static bool whole(const char *why) {
    if (S.trace) fprintf(stderr, "check-ifaces: whole program: %s\n", why);
    return false;
}

/* ── The files of the source ─────────────────────────────────────────────── */

static Iron_Digest digest_of(const char *s, size_t n) {
    Iron_Digest d = iron_digest_start(IFACES_FORMAT);
    iron_digest_bytes(&d, s, n);
    return iron_digest_end(d);
}

/* The names a file imports, each with a space after it, into `out` (stb_ds).
 * False when the lexer has something to say: a string that does not end in
 * the file goes on in the next. */
static bool imports_of(const Now *now, char **out) {
    size_t n = (size_t)(now->end - now->text);
    char *text = (char *)grown(NULL, n + 1);
    memcpy(text, now->text, n);
    text[n] = '\0';
    Iron_Arena arena = iron_arena_create(4096);
    Iron_DiagList diags = iron_diaglist_create();
    Iron_Lexer lexer = iron_lexer_create(text, "", &arena, &diags);
    const char **names = iron_lex_imports(&lexer);
    bool ok = diags.count == 0 && strlen(text) == n;
    for (ptrdiff_t i = 0; ok && i < arrlen(names); i++) {
        size_t len = strlen(names[i]);
        memcpy(arraddnptr(*out, len), names[i], len);
        arrput(*out, ' ');
    }
    arrfree(names);
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    free(text);
    return ok;
}

/* What `iron` packed: a marker with the length of the file under it, the
 * file, and the next. Lines between files that are not markers are the
 * packer's own comments. */
static bool find_files(void) {
    const char *p = S.source + S.library, *stop = S.source + S.len;
    const size_t open = strlen(IRON_FILE_MARKER_OPEN);
    while (p < stop) {
        const char *nl = memchr(p, '\n', (size_t)(stop - p));
        const char *line_end = nl ? nl : stop;
        size_t n = (size_t)(line_end - p);
        if (n < open || memcmp(p, IRON_FILE_MARKER_OPEN, open) != 0) {
            size_t blank = strspn(p, " \t\r");
            if (blank < n && iron_comment_intro_len(p, n) == 0) return false;
            if (!nl) break;
            p = nl + 1;
            continue;
        }
        Iron_FileMarker m;
        size_t intro = iron_comment_intro_len(p, n);
        if (!iron_file_marker_parse(p + intro, n - intro, &m) || !m.has_lines || !nl) return false;
        Now f = { m.name, m.name_len, p, nl + 1, NULL, { 0, 0 }, -1, -1, false };
        const char *q = nl + 1;
        for (uint32_t i = 0; i < m.lines; i++) {
            const char *e = q < stop ? memchr(q, '\n', (size_t)(stop - q)) : NULL;
            if (!e) return false;
            q = e + 1;
        }
        f.end = q;
        f.digest = digest_of(f.text, (size_t)(f.end - f.text));
        arrput(S.now, f);
        p = q;
    }
    return arrlen(S.now) > 1;
}

static const Now *file_of(const char *path, int *last) {
    int n = (int)arrlen(S.now);
    size_t len = strlen(path);
    for (int k = 0; k < n; k++) {
        int i = (*last + k) % n;
        if (S.now[i].path_len == len && memcmp(S.now[i].path, path, len) == 0) {
            *last = i;
            return &S.now[i];
        }
    }
    return NULL;
}

/* ── The kept file ───────────────────────────────────────────────────────── */

static uint64_t sum_of(const Header *h, const void *rest, size_t n) {
    Iron_Digest d = iron_digest_start(IFACES_FORMAT);
    iron_digest_bytes(&d, &h->compiler, sizeof(*h) - offsetof(Header, compiler));
    iron_digest_bytes(&d, rest, n);
    return iron_digest_end(d).a;
}

static void store_free(void) {
    free((void *)(uintptr_t)S.old.h);
    memset(&S.old, 0, sizeof(S.old));
}

static bool store_load(void) {
    FILE *f = (fopen)(S.path, "rb");
    if (!f) return false;
    char *all = NULL;
    size_t size = 0;
    if (fseek(f, 0, SEEK_END) == 0) {
        long end = ftell(f);
        if (end >= (long)sizeof(Header) && fseek(f, 0, SEEK_SET) == 0) {
            all = (char *)malloc((size_t)end);
            if (all && fread(all, 1, (size_t)end, f) == (size_t)end) size = (size_t)end;
        }
    }
    fclose(f);
    const Header *h = (const Header *)(const void *)all;
    size_t at = sizeof(Header);
    bool ok = size > 0 && memcmp(h->magic, k_magic, 8) == 0 &&
              h->compiler.a == S.compiler.a && h->compiler.b == S.compiler.b;
    if (ok) {
        S.old.h = h;
        S.old.files = (const File *)(const void *)(all + at);
        at += (size_t)h->files * sizeof(File);
        S.old.words = (const uint64_t *)(const void *)(all + at);
        at += (size_t)h->words * sizeof(uint64_t);
        S.old.entries = (const Entry *)(const void *)(all + at);
        at += (size_t)h->entries * sizeof(Entry);
        S.old.bytes = all + at;
        at += h->bytes;
        /* (The sum stands for every offset in it.) */
        ok = at == size && sum_of(h, all + sizeof(Header), size - sizeof(Header)) == h->sum;
    }
    if (!ok) { memset(&S.old, 0, sizeof(S.old)); free(all); }
    return ok;
}

static void maker_free(Maker *m) {
    arrfree(m->files);
    arrfree(m->entries);
    arrfree(m->words);
    arrfree(m->bytes);
    memset(m, 0, sizeof(*m));
}

static uint32_t add_bytes(Maker *m, const char *s, size_t n) {
    size_t at = (size_t)arrlen(m->bytes);
    if (n) memcpy(arraddnptr(m->bytes, n), s, n);
    return (uint32_t)at;
}

static uint32_t add_words(Maker *m, const uint64_t *w, size_t n) {
    size_t at = (size_t)arrlen(m->words);
    if (n) memcpy(arraddnptr(m->words, n), w, n * sizeof(*w));
    return (uint32_t)at;
}

/* Copies a file with its entries out of the arrays of a store or maker. */
static void add_file(Maker *m, const File *files, const Entry *entries, const uint64_t *words,
                     const char *bytes, int which) {
    File f = files[which];
    uint32_t first = f.entry;
    f.path = add_bytes(m, bytes + f.path, f.path_len);
    f.word = add_words(m, words + f.word, f.word_count);
    f.import = add_bytes(m, bytes + f.import, f.import_len);
    f.entry = (uint32_t)arrlen(m->entries);
    for (uint32_t i = 0; i < f.entry_count; i++) {
        Entry e = entries[first + i];
        e.file = (uint32_t)arrlen(m->files);
        e.text = add_bytes(m, bytes + e.text, e.text_len);
        e.word = add_words(m, words + e.word, e.word_count);
        e.name = add_words(m, words + e.name, e.name_count);
        arrput(m->entries, e);
    }
    arrput(m->files, f);
}

/* Written whole to a file of its own and renamed: a check that runs at the
 * same time reads one complete store or the other. */
static void store_save(const Maker *m) {
    Header h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, k_magic, 8);
    h.compiler = S.compiler;
    h.config = S.config;
    h.files = (uint32_t)arrlen(m->files);
    h.entries = (uint32_t)arrlen(m->entries);
    h.words = (uint32_t)arrlen(m->words);
    h.bytes = (uint32_t)arrlen(m->bytes);
    h.handles = S.handles ? 1 : 0;
    size_t sizes[4] = { h.files * sizeof(File), h.words * sizeof(uint64_t),
                        h.entries * sizeof(Entry), h.bytes };
    const void *parts[4] = { m->files, m->words, m->entries, m->bytes };
    size_t total = sizeof(h) + sizes[0] + sizes[1] + sizes[2] + sizes[3];
    if (total > UINT32_MAX) return;
    char *all = (char *)grown(NULL, total);
    size_t at = sizeof(h);
    for (int i = 0; i < 4; i++) {
        if (sizes[i]) memcpy(all + at, parts[i], sizes[i]);
        at += sizes[i];
    }
    h.sum = sum_of(&h, all + sizeof(h), total - sizeof(h));
    memcpy(all, &h, sizeof(h));

    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.XXXXXX", S.path) < (int)sizeof(tmp)) {
        iron_borrow_cache_make_dir(S.dir);
        int fd = mkstemp(tmp);
        if (fd >= 0) {
            bool ok = true;
            for (size_t done = 0; ok && done < total;) {
                ssize_t n = write(fd, all + done, total - done);
                if (n <= 0) ok = false;
                else done += (size_t)n;
            }
            if (close(fd) != 0) ok = false;
            if (!ok || rename(tmp, S.path) != 0) (void)remove(tmp);
        }
    }
    free(all);
}

/* ── The interfaces of a file ────────────────────────────────────────────── */

static void put(FILE *out, const char *s, size_t n) {
    if (n) (void)fwrite(s, 1, n, out);
}

/* Source text, without the lines that bound the capabilities of what is
 * below them (`//iron:caps`): the hint lines state what it was found to
 * have, which is all a caller asks. */
static void put_source(FILE *out, const char *s, size_t n) {
    static const char k_caps[] = "iron:caps";
    const char *stop = s + n;
    while (s < stop) {
        const char *hit = s;
        for (;; hit++) {
            hit = memchr(hit, 'i', (size_t)(stop - hit));
            if (!hit || (size_t)(stop - hit) < sizeof(k_caps) - 1) { hit = NULL; break; }
            if (hit - s >= 2 && memcmp(hit, k_caps, sizeof(k_caps) - 1) == 0 &&
                ((hit[-1] == '/' && hit[-2] == '/') || (hit[-1] == '-' && hit[-2] == '-')))
                break;
        }
        if (!hit) { put(out, s, (size_t)(stop - s)); return; }
        put(out, s, (size_t)(hit - 2 - s));
        const char *nl = memchr(hit, '\n', (size_t)(stop - hit));
        s = nl ? nl : stop;
    }
}

static bool is_generic(const Iron_DeclText *t, const NameAt *generics) {
    for (int i = 0; i < t->decl_count; i++) {
        const Iron_Node *d = t->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)d)->generic_param_count > 0)
            return true;
        if (d->kind == IRON_NODE_OBJECT_DECL &&
            ((const Iron_ObjectDecl *)d)->generic_param_count > 0)
            return true;
        if (d->kind == IRON_NODE_ENUM_DECL && ((const Iron_EnumDecl *)d)->generic_param_count > 0)
            return true;
        if (d->kind == IRON_NODE_INTERFACE_DECL) {
            const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)d;
            for (int m = 0; m < id->method_count; m++)
                if (id->method_sigs[m] && id->method_sigs[m]->kind == IRON_NODE_FUNC_DECL &&
                    ((const Iron_FuncDecl *)id->method_sigs[m])->body)
                    return true;
        }
        if (d->kind == IRON_NODE_METHOD_DECL) {
            const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
            if (md->generic_param_count > 0 || md->is_array_extension) return true;
            /* (hmgeti wants a table it may set up.) */
            NameAt *g = (NameAt *)(uintptr_t)generics;
            if (md->type_name && hmgeti(g, iron_name_hash(md->type_name, strlen(md->type_name))) >= 0)
                return true;
        }
    }
    return false;
}

/* The interface of `t` into `out`; false when it cannot be written. */
static bool write_iface(FILE *out, const Iron_StubBorrow *hints, const Iron_DeclText *t,
                        bool generic, int number) {
    const char *src = S.sliced ? S.slice : S.source;
    int types = 0;
    bool fresh = false;
    (void)iron_borrow_stub_types_taken(hints, &types);
    const Iron_Node *first = t->decl_count > 0 ? t->decls[0] : NULL;
    if (first && (first->kind == IRON_NODE_VAL_DECL || first->kind == IRON_NODE_VAR_DECL)) {
        bool val = first->kind == IRON_NODE_VAL_DECL;
        bool pub = val ? ((const Iron_ValDecl *)first)->is_pub : ((const Iron_VarDecl *)first)->is_pub;
        if (!iron_print_stub_global(out, t->decls[0], pub)) return false;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)first;
        fresh = val && vd->binding_count == 0 && vd->init && vd->init->kind == IRON_NODE_RC;
        if (fresh) fprintf(out, "//iron:clashes fresh(%s);\n", vd->name);
    } else {
        if (t->uncut) return false;
        uint32_t at = t->from;
        for (int c = 0; c < t->cut_count; c++) {
            const Iron_DeclCut *cut = &t->cuts[c];
            if (cut->at < at || cut->end > t->to || (cut->end && cut->end < cut->keep)) return false;
            put_source(out, src + at, cut->at - at);
            at = cut->at;
            fputc('\n', out);
            /* No slice is made where a stamp is read (usable_command). */
            hints->emit(hints->ctx, cut->decl, "", out);
            if (generic || !cut->end) continue;
            put_source(out, src + at, cut->keep - at);
            fputc('\n', out);
            at = cut->end;
        }
        put_source(out, src + at, t->to - at);
    }
    /* The types the lines name, where a reader looks for them. */
    const char **named = iron_borrow_stub_types_taken(hints, &types);
    if (types > 0 || fresh) {
        fprintf(out, "%sfunc %s%d(", fresh ? "" : "\n", IRON_STUB_CHANGES_TYPES, number);
        for (int i = 0; i < types; i++) fprintf(out, "%s_%d: %s", i ? ", " : "", i, named[i]);
        fprintf(out, ") {\n}");
    }
    fputs("\n\n", out);
    return true;
}

/* What the files in `program` add to the question whether the facts about
 * handles are inferred (borrow_handles.h), which a slice cannot ask of itself:
 * a global or `main` may be in a file it does not have. A slice with another
 * answer than the program gave its functions other summaries (#4272). */
static void note_handles(const Iron_Node *d, unsigned bits, int *last) {
    if (!bits) return;
    const char *file = d->span.filename;
    const Now *now = !file || iron_origin_is_standard(file) ? NULL : file_of(file, last);
    if (!now) {
        /* (The text of an interface counts with the file it is of.) */
        if (!file || !iron_origin_is_library_stub(file)) S.library_handles |= bits;
    } else if (now->made >= 0) {
        S.made.files[now->made].flags |= (bits & IRON_HANDLES_MAIN ? MAIN : 0u) |
                                         (bits & IRON_HANDLES_MATTER ? HANDLES : 0u);
    }
}

static void ask_handles(const Iron_Program *program) {
    int last = 0;
    S.library_handles = 0;
    for (int i = 0; i < program->decl_count + program->prelude_decl_count; i++)
        note_handles(program->decls[i], iron_borrow_handles_of(program->decls[i]), &last);
    for (int i = 0; i < program->generic_template_count; i++)
        note_handles(program->generic_templates[i],
                     iron_borrow_handles_of(program->generic_templates[i]) & IRON_HANDLES_MATTER, &last);
    unsigned bits = S.library_handles;
    for (ptrdiff_t i = 0; i < arrlen(S.now); i++) {
        const Now *now = &S.now[i];
        uint32_t flags = now->made >= 0 ? S.made.files[now->made].flags : S.old.files[now->old].flags;
        bits |= (flags & MAIN ? IRON_HANDLES_MAIN : 0u) | (flags & HANDLES ? IRON_HANDLES_MATTER : 0u);
    }
    S.handles = iron_borrow_handles_joined(bits);
}

/* The interfaces of the files of `program` that `wanted` says, into
 * S.made. NULL, or why they cannot be kept. */
static const char *make_ifaces(Iron_Program *program, const Iron_BorrowResult *borrow, bool all) {
    maker_free(&S.made);
    for (ptrdiff_t i = 0; i < arrlen(S.now); i++) S.now[i].made = -1;
    if (!program->texts || !borrow) return "its declarations are not known";
    const char *why = NULL;
    NameAt *library = NULL, *generics = NULL;
    int last = 0;
    const char *file = NULL;
    int kind = 0;
    for (const Iron_DeclText *t = program->texts; t && !why; t = t->next) {
        if (t->is_instance) continue;
        if (t->file != file) {
            file = t->file;
            kind = iron_stdlib_origin_classify(file);
            if (kind == 1 && !iron_origin_is_standard(file)) kind = 0;
        }
        if (kind < 0) why = "which files are the library's is not known";
        for (int k = 0; kind == 1 && k < t->declare_count; k++) hmput(library, t->declares[k], 1);
        for (int k = 0; k < t->decl_count; k++) {
            const Iron_Node *d = t->decls[k];
            if (d && d->kind == IRON_NODE_OBJECT_DECL &&
                ((const Iron_ObjectDecl *)d)->generic_param_count > 0)
                for (int n = 0; n < t->declare_count; n++) hmput(generics, t->declares[n], 1);
        }
    }

    Iron_StubBorrow hints = iron_borrow_stub_writer(borrow, program);
    if (!why && !hints.ctx) why = "no hints";
    iron_borrow_stub_no_stamps(&hints);
    char *text = NULL;
    size_t size = 0;
    FILE *out = why ? NULL : open_memstream(&text, &size);
    if (!why && !out) why = "no memory";
    int made = -1, number = 0;
    file = NULL;
    for (const Iron_DeclText *t = program->texts; t && !why; t = t->next) {
        if (t->is_instance) continue;
        if (t->file != file) {
            file = t->file;
            made = -1;
            if (!iron_origin_is_standard(file)) {
                if (iron_origin_is_library_stub(file)) {
                    if (all) why = "the package has a library's stub";
                } else {
                    Now *now = (Now *)(uintptr_t)file_of(file, &last);
                    if (!now) {
                        why = "a declaration of no file";
                    } else if (now->made >= 0) {
                        why = "one file is in it twice";
                    } else {
                        File f;
                        memset(&f, 0, sizeof(f));
                        f.text = now->digest;
                        f.path = add_bytes(&S.made, now->path, now->path_len);
                        f.path_len = (uint32_t)now->path_len;
                        f.entry = (uint32_t)arrlen(S.made.entries);
                        f.size = (uint32_t)(now->end - now->text);
                        now->made = made = (int)arrlen(S.made.files);
                        arrput(S.made.files, f);
                        number = 0;
                    }
                }
            }
        }
        if (made < 0 || why) continue;
        if (t->has_task && ON("tasks")) why = "it starts a task";
        if (t->has_comptime && ON("comptime")) why = "it evaluates something at compile time";
        const Iron_Node *d = t->decl_count > 0 ? t->decls[0] : NULL;
        if (why || (d && d->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)d)->is_test))
            continue;
        Entry e;
        memset(&e, 0, sizeof(e));
        e.file = (uint32_t)made;
        bool generic = is_generic(t, generics);
        /* One of the library's is for the whole package; one of the package's
         * own only asks whether the file is there. */
        if (t->is_import && !(d && d->kind == IRON_NODE_IMPORT_DECL &&
                              !iron_is_stdlib_module(((const Iron_ImportDecl *)d)->path)) &&
            ON("imports"))
            e.flags |= UNNAMED;
        if (t->has_block && ON("blocks")) e.flags |= UNNAMED;
        if (t->is_extension && ON("list methods")) e.flags |= UNNAMED;
        for (int k = 0; k < t->declare_count; k++)
            if (hmgeti(library, t->declares[k]) >= 0 && ON("library names")) e.flags |= UNNAMED;
        for (int k = 0; k < t->adds_to_count; k++)
            if (hmgeti(library, t->adds_to[k]) >= 0 && ON("library types")) e.flags |= UNNAMED;
        rewind(out);
        if (!write_iface(out, &hints, t, generic, number++)) {
            why = "a declaration has no interface";
            break;
        }
        long end = ftell(out);
        if (fflush(out) != 0 || end < 0) { why = "no memory"; break; }
        e.text_len = (uint32_t)end;
        e.text = add_bytes(&S.made, text, (size_t)end);
        uint64_t *words = iron_text_words(text, (size_t)end);
        e.word_count = (uint32_t)arrlen(words);
        e.word = add_words(&S.made, words, e.word_count);
        arrfree(words);
        int adds = ON("added") ? t->adds_to_count : 0;
        e.name_count = (uint32_t)(t->declare_count + adds);
        e.name = add_words(&S.made, t->declares, (size_t)t->declare_count);
        (void)add_words(&S.made, t->adds_to, (size_t)adds);
        arrput(S.made.entries, e);
        S.made.files[made].entry_count++;
    }
    if (out) fclose(out);
    free(text);
    if (hints.ctx) hints.finish(hints.ctx, NULL, NULL);
    hmfree(generics);

    hmfree(library);

    /* A file with no declaration has no entry, and is one all the same. */
    for (ptrdiff_t i = 0; !why && i < arrlen(S.now); i++) {
        Now *now = &S.now[i];
        if (!all && !now->in) continue;
        if (now->made < 0) {
            File f;
            memset(&f, 0, sizeof(f));
            f.text = now->digest;
            f.path = add_bytes(&S.made, now->path, now->path_len);
            f.path_len = (uint32_t)now->path_len;
            f.entry = (uint32_t)arrlen(S.made.entries);
            f.size = (uint32_t)(now->end - now->text);
            now->made = (int)arrlen(S.made.files);
            arrput(S.made.files, f);
        }
        uint64_t *words = iron_text_words(now->text, (size_t)(now->end - now->text));
        File *f = &S.made.files[now->made];
        f->word_count = (uint32_t)arrlen(words);
        f->word = add_words(&S.made, words, f->word_count);
        arrfree(words);
        char *imports = NULL;
        if (!imports_of(now, &imports)) why = "a file does not end where its text does";
        f->import_len = (uint32_t)arrlen(imports);
        f->import = add_bytes(&S.made, imports, f->import_len);
        arrfree(imports);
    }

    /* What the initializers of the globals run and read. */
    const Iron_Node **walked = iron_global_init_walked();
    last = 0;
    for (ptrdiff_t i = 0; !why && i < arrlen(walked); i++) {
        file = walked[i]->span.filename;
        if (!file || iron_origin_is_standard(file)) continue;
        if (iron_origin_is_library_stub(file)) {
            if (!ON("initializers")) continue;
            why = "a global is initialized through a file that is not in the slice";
            break;
        }
        const Now *now = file_of(file, &last);
        if (now && now->made >= 0) S.made.files[now->made].flags |= ON("initialized") ? INIT : 0;
        else why = "a global is initialized through a file that is not known";
    }
    arrfree(walked);
    const Iron_ModuleUse *uses;
    int used = 0;
    (void)iron_module_uses(&uses, &used);
    for (int i = 0; !why && i < used; i++) {
        const Now *now = file_of(uses[i].key, &last);
        if (now && now->made >= 0) S.made.files[now->made].modules = uses[i].value;
    }
    int closures = 0;
    const char *const *held = iron_effects_closure_files(&closures);
    for (int i = 0; !why && i < closures; i++) {
        const Now *now = file_of(held[i], &last);
        if (now && now->made >= 0) S.made.files[now->made].flags |= ON("closures") ? CLOSURE : 0;
    }
    if (!why) ask_handles(program);
    return why;
}

/* Does the program import a module of the library that no file of it uses
 * (W0611)? The files that are not in the slice say what they use. */
static bool import_unused(void) {
    const Iron_ModuleUse *uses;
    int count;
    if (!iron_module_uses(&uses, &count)) return false;  /* an error comes first */
    uint64_t imported = 0, used = 0;
    for (ptrdiff_t i = 0; i < arrlen(S.now); i++) {
        const Now *now = &S.now[i];
        bool made = now->made >= 0;
        const File *f = made ? &S.made.files[now->made] : &S.old.files[now->old];
        const char *s = (made ? S.made.bytes : S.old.bytes) + f->import, *stop = s + f->import_len;
        used |= f->modules;
        for (const char *e; s < stop && (e = memchr(s, ' ', (size_t)(stop - s))) != NULL; s = e + 1)
            imported |= iron_module_bit(s, (size_t)(e - s));
    }
    return (imported & ~used) != 0;
}

/* ── What an edit reaches ────────────────────────────────────────────────── */

static bool any_dirty(const uint64_t *words, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        if (hmgeti(S.dirty, words[i]) >= 0) return true;
    return false;
}

static bool soil(const uint64_t *names, uint32_t n) {
    bool fresh = false;
    for (uint32_t i = 0; i < n; i++) {
        if (hmgeti(S.dirty, names[i]) >= 0) continue;
        hmput(S.dirty, names[i], 1);
        fresh = true;
    }
    return fresh;
}

/* An interface that names a dirty name means something else now, whatever
 * its text: its own names are dirty too. */
static void spread(const Entry *entries, uint32_t n, const uint64_t *words, bool *fresh) {
    for (uint32_t i = 0; i < n; i++)
        if (any_dirty(words + entries[i].word, entries[i].word_count) &&
            soil(words + entries[i].name, entries[i].name_count))
            *fresh = true;
}

/* Which files use a dirty name: they join the slice. */
static bool join_dirty(void) {
    if (hmlen(S.dirty) == 0) return false;
    for (bool fresh = ON("spread"); fresh;) {
        fresh = false;
        spread(S.old.entries, S.old.h->entries, S.old.words, &fresh);
        spread(S.made.entries, (uint32_t)arrlen(S.made.entries), S.made.words, &fresh);
    }
    bool joined = false;
    for (ptrdiff_t i = 0; i < arrlen(S.now); i++) {
        Now *now = &S.now[i];
        if (now->in) continue;
        const File *f = &S.old.files[now->old];
        if (ON("users") && any_dirty(S.old.words + f->word, f->word_count)) now->in = joined = true;
    }
    return joined;
}

#ifdef IRON_CHECK_REUSE_MUTANT
/* The hint lines of a text, or the others, one by one. */
static const char *next_line(const char **s, const char *stop, bool hints, size_t *n) {
    bool after_types = false;   /* the `}` of the function of the types */
    while (*s < stop) {
        const char *at = *s, *nl = memchr(at, '\n', (size_t)(stop - at));
        *s = nl ? nl + 1 : stop;
        *n = (size_t)(*s - at);
        bool hint = strncmp(at, "//iron:", 7) == 0 || after_types ||
                    strncmp(at, "func " IRON_STUB_CHANGES_PREFIX, 5 + strlen(IRON_STUB_CHANGES_PREFIX)) == 0;
        after_types = !after_types && hint && at[0] == 'f';
        if (hint == hints) return at;
    }
    return NULL;
}

static bool same_lines(const Entry *a, const Entry *b, bool hints) {
    const char *s = S.old.bytes + a->text, *t = S.made.bytes + b->text;
    const char *s_stop = s + a->text_len, *t_stop = t + b->text_len;
    for (;;) {
        size_t n = 0, m = 0;
        const char *x = next_line(&s, s_stop, hints, &n), *y = next_line(&t, t_stop, hints, &m);
        if (!x || !y) return !x && !y;
        if (n != m || memcmp(x, y, n) != 0) return false;
    }
}
#endif

static bool same_entry(const Entry *a, const Entry *b) {
#ifdef IRON_CHECK_REUSE_MUTANT
    if (!ON("hint lines")) return a->flags == b->flags && same_lines(a, b, false);
    if (!ON("declaration")) return a->flags == b->flags && same_lines(a, b, true);
#endif
    return a->flags == b->flags && a->text_len == b->text_len &&
           memcmp(S.old.bytes + a->text, S.made.bytes + b->text, a->text_len) == 0;
}

/* The entries of a file before and now: the names of those that are not in
 * both are dirty. NULL, or why a slice cannot tell. */
static const char *compare_file(const File *was, const File *is) {
    const Entry *a = was ? S.old.entries + was->entry : NULL;
    const Entry *b = is ? S.made.entries + is->entry : NULL;
    uint32_t n = was ? was->entry_count : 0, m = is ? is->entry_count : 0, i = 0;
    /* Nearly always nothing but a body changed. */
    while (i < n && i < m && same_entry(&a[i], &b[i])) i++;
    if (i == n && i == m) return NULL;
    bool *kept = (bool *)calloc((size_t)m + 1, sizeof(bool));
    if (!kept) iron_oom_abort("check_ifaces.c:compare");
    for (uint32_t k = 0; k < i; k++) kept[k] = true;
    const char *why = NULL;
    for (uint32_t x = i; x < n; x++) {
        uint32_t y = i;
        while (y < m && (kept[y] || !same_entry(&a[x], &b[y]))) y++;
        if (y == m) {
            if (a[x].flags & UNNAMED) why = "what changed applies without being named";
            if (ON("gone")) soil(S.old.words + a[x].name, a[x].name_count);
            continue;
        }
        kept[y] = true;
    }
    for (uint32_t y = i; y < m; y++) {
        if (kept[y]) continue;
        if (b[y].flags & UNNAMED) why = "what changed applies without being named";
        if (ON("new")) soil(S.made.words + b[y].name, b[y].name_count);
    }
    free(kept);
    return why;
}

/* ── The slice ───────────────────────────────────────────────────────────── */

static void slice_text(const char *s, size_t n) {
    if (n) memcpy(arraddnptr(S.slice, n), s, n);
}

/* `chosen`: the entries of the store the slice takes. */
static void choose(bool *chosen) {
    const Store *o = &S.old;
    int *file_now = (int *)grown(NULL, sizeof(int) * (o->h->files + 1u));
    for (uint32_t i = 0; i < o->h->files; i++) file_now[i] = -1;
    for (ptrdiff_t i = 0; i < arrlen(S.now); i++)
        if (S.now[i].old >= 0) file_now[S.now[i].old] = (int)i;
    /* name -> the entries of it, as a list through `next`. */
    NameAt *heads = NULL;
    size_t names = 0;
    for (uint32_t i = 0; i < o->h->entries; i++) names += o->entries[i].name_count;
    int *next = (int *)grown(NULL, sizeof(int) * (names + 1));
    int *entry = (int *)grown(NULL, sizeof(int) * (names + 1));
    size_t at = 0;
    for (uint32_t i = 0; i < o->h->entries; i++) {
        const Entry *e = &o->entries[i];
        for (uint32_t k = 0; k < e->name_count; k++, at++) {
            uint64_t name = o->words[e->name + k];
            ptrdiff_t h = hmgeti(heads, name);
            entry[at] = (int)i;
            next[at] = h >= 0 ? heads[h].value : -1;
            hmput(heads, name, (int)at);
        }
    }
    /* What a closure holds is not in the interface of its file, and may end
     * wherever a function value does. */
    for (uint32_t i = 0; i < o->h->files; i++)
        if (file_now[i] >= 0 && (o->files[i].flags & CLOSURE)) S.now[file_now[i]].in = true;
    int *todo = NULL;
    NameAt *seen = NULL;
    #define WORD(w) do {                                                         \
        uint64_t w_ = (w);                                                       \
        ptrdiff_t h_ = hmgeti(heads, w_);                                        \
        if (h_ < 0 || hmgeti(seen, w_) >= 0) break;                              \
        hmput(seen, w_, 1);                                                      \
        for (int l_ = heads[h_].value; l_ >= 0; l_ = next[l_])                   \
            if (!chosen[entry[l_]]) { chosen[entry[l_]] = true; arrput(todo, entry[l_]); } \
    } while (0)
    NameAt *texts = NULL;   /* `import json` once, however many files say it */
    for (uint32_t i = 0; i < o->h->entries; i++) {
        const Entry *e = &o->entries[i];
        if (!(e->flags & UNNAMED)) continue;
        uint64_t text = iron_name_hash(o->bytes + e->text, e->text_len);
        if (hmgeti(texts, text) >= 0 && file_now[e->file] >= 0) continue;
        if (file_now[e->file] >= 0 && !S.now[file_now[e->file]].in) hmput(texts, text, 1);
        chosen[i] = true;
        arrput(todo, (int)i);
    }
    hmfree(texts);
    for (ptrdiff_t i = 0; i < arrlen(S.now); i++) {
        if (!S.now[i].in) continue;
        uint64_t *words = iron_text_words(S.now[i].text, (size_t)(S.now[i].end - S.now[i].text));
        for (ptrdiff_t k = 0; k < arrlen(words); k++) WORD(words[k]);
        arrfree(words);
    }
    while (arrlen(todo) > 0) {
        const Entry *e = &o->entries[arrpop(todo)];
        int n = file_now[e->file];
        if (n < 0 || S.now[n].in) continue;
        for (uint32_t k = 0; k < e->word_count; k++) WORD(o->words[e->word + k]);
    }
    #undef WORD
    arrfree(todo);
    hmfree(seen);
    hmfree(heads);
    free(next);
    free(entry);
    free(file_now);
}

/* False when the whole program is to be checked instead. */
static bool make_slice(void) {
    const Store *o = &S.old;
    bool *chosen = (bool *)calloc((size_t)o->h->entries + 1, sizeof(bool));
    if (!chosen) iron_oom_abort("check_ifaces.c:chosen");
    choose(chosen);
    size_t in = 0;
    int files = 0;
    const char *why = NULL;
    for (ptrdiff_t i = 0; i < arrlen(S.now); i++) {
        const Now *now = &S.now[i];
        if (!now->in) continue;
        in += (size_t)(now->end - now->text);
        files++;
        /* A file with an initializer of another's is as good as changed. */
        if (now->old >= 0 && (o->files[now->old].flags & INIT))
            why = "the initializer of a global goes through a changed file";
    }
    if (!why && in * 2 > S.len - S.library) why = "most of it is to be checked again";
    if (why) {
        free(chosen);
        return whole(why);
    }
    arrsetlen(S.slice, 0);
    slice_text(S.source, S.library);
    int taken = 0;
    for (ptrdiff_t i = 0; i < arrlen(S.now); i++) {
        const Now *now = &S.now[i];
        if (now->in) {
            slice_text(now->marker, (size_t)(now->end - now->marker));
            continue;
        }
        const File *f = &o->files[now->old];
        size_t mark = 0, body = 0;
        unsigned long lines = 1;
        char line[64];
        int n = snprintf(line, sizeof(line), "-- iron-stub-borrow: %d\n", IRON_STUB_BORROW_VERSION);
        for (uint32_t k = 0; k < f->entry_count; k++) {
            const Entry *e = &o->entries[f->entry + k];
            if (!chosen[f->entry + k]) continue;
            taken++;
            body += e->text_len;
            const char *t = o->bytes + e->text;
            for (uint32_t c = 0; c < e->text_len; c++) lines += t[c] == '\n';
        }
        if (body == 0) continue;
        (void)mark;
        slice_text(IRON_FILE_MARKER_OPEN, strlen(IRON_FILE_MARKER_OPEN));
        slice_text(now->path, now->path_len);
        char tail[96];
        int m = snprintf(tail, sizeof(tail), ".iron-stub\" @line: 1 @lines: %lu\n", lines);
        slice_text(tail, (size_t)m);
        slice_text(line, (size_t)n);
        for (uint32_t k = 0; k < f->entry_count; k++)
            if (chosen[f->entry + k])
                slice_text(o->bytes + o->entries[f->entry + k].text, o->entries[f->entry + k].text_len);
    }
    free(chosen);
    arrput(S.slice, '\0');
    if (S.trace)
        fprintf(stderr, "check-ifaces: %d of %d files, %d interfaces, %zu of %zu bytes\n", files,
                (int)arrlen(S.now), taken, (size_t)arrlen(S.slice) - 1 - S.library, S.len - S.library);
    if (S.trace && getenv("IRON_CHECK_IFACES_DUMP")) {
        FILE *f = (fopen)(getenv("IRON_CHECK_IFACES_DUMP"), "wb");
        if (f) { put(f, S.slice + S.library, (size_t)arrlen(S.slice) - 1 - S.library); fclose(f); }
    }
    return true;
}

/* ── One check ───────────────────────────────────────────────────────────── */

/* A slice answers for a plain check and nothing more: whatever reads the
 * stamp or the report of every function wants every function. */
static bool usable_command(int argc, char **argv) {
    static const char *const k_with_value[] = {
        "--borrow-cache-dir=", "--result-cache-dir=", "--caps=", "--caps-path=",
        "--format=", "--borrow-check=on", "--borrow-check=off",
    };
    static const char *const k_plain[] = {
        "check", "--packed-source", "--borrow-check", "--no-borrow-check", "--elide-checks",
        "--no-elide-checks", "--warnings-as-errors", "--no-warnings-as-errors",
    };
    int files = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        bool known = false;
        if (strcmp(a, "--package-root") == 0 && i + 1 < argc) { i++; continue; }
        if (a[0] != '-' && strcmp(a, "check") != 0 && files++ == 0) continue;
        for (size_t k = 0; !known && k < sizeof(k_plain) / sizeof(k_plain[0]); k++)
            known = strcmp(a, k_plain[k]) == 0;
        for (size_t k = 0; !known && k < sizeof(k_with_value) / sizeof(k_with_value[0]); k++)
            known = strncmp(a, k_with_value[k], strlen(k_with_value[k])) == 0;
        size_t n = strlen(a);
        if (!known && strncmp(a, "--borrow-check-path=", 20) == 0)
            known = (n > 4 && strcmp(a + n - 4, "=off") == 0) || strcmp(a + n - 3, "=on") == 0;
        if (!known) return false;
    }
    return true;
}

static void forget(void) {
    arrfree(S.now);
    arrfree(S.slice);
    hmfree(S.dirty);
    S.now = NULL;
    S.slice = NULL;
    S.dirty = NULL;
    maker_free(&S.made);
    store_free();
    if (S.open) {
        iron_effects_note_closures(false);
        iron_module_uses_note(false);
    }
    iron_global_init_note(false);
    S.open = S.sliced = S.clean = S.expected = S.found = false;
    S.rounds = S.errors = 0;
}

static bool same_path(const Now *now, const File *f) {
    return now->path_len == f->path_len && memcmp(now->path, S.old.bytes + f->path, f->path_len) == 0;
}

/* Pairs the files with the kept ones and finds what changed. (The order of
 * files and declarations changes no report: globals are initialized in the
 * order they need, and two declarations of one name are an error.) NULL, or
 * why a slice cannot tell. */
static const char *find_changes(void) {
    NameAt *at = NULL;
    for (uint32_t i = 0; i < S.old.h->files; i++) {
        const File *f = &S.old.files[i];
        hmput(at, iron_name_hash(S.old.bytes + f->path, f->path_len), (int)i);
    }
    const char *why = NULL;
    int changed = 0;
    bool *there = (bool *)calloc((size_t)S.old.h->files + 1, sizeof(bool));
    if (!there) iron_oom_abort("check_ifaces.c:there");
    for (ptrdiff_t i = 0; i < arrlen(S.now); i++) {
        Now *now = &S.now[i];
        ptrdiff_t h = hmgeti(at, iron_name_hash(now->path, now->path_len));
        if (h >= 0 && same_path(now, &S.old.files[at[h].value])) {
            now->old = at[h].value;
            there[now->old] = true;
        }
        const File *f = now->old >= 0 ? &S.old.files[now->old] : NULL;
        now->in = !f || f->text.a != now->digest.a || f->text.b != now->digest.b;
        changed += now->in ? 1 : 0;
    }
    for (uint32_t i = 0; i < S.old.h->files; i++) {
        if (there[i]) continue;
        changed++;
        /* Whoever imports it is not looked for. */
        if (ON("file gone")) why = "a file is gone";
        const char *w = compare_file(&S.old.files[i], NULL);
        if (w) why = w;
    }
    free(there);
    hmfree(at);
    if (S.trace) fprintf(stderr, "check-ifaces: %d files changed\n", changed);
    (void)join_dirty();
    return why;
}

/* What does not depend on the library or the command: where the store is, the
 * files of the source from `skip` on, and what is kept of them. */
static bool look(const char *source, size_t len, size_t skip) {
    const char *dir = iron_borrow_cache_config_dir(), *mode = getenv("IRON_CHECK_IFACES");
    if (!dir || (mode && strcmp(mode, "off") == 0) || !iron_file_markers_packed_source() ||
        !iron_check_reuse_compiler(&S.compiler) ||
        snprintf(S.dir, sizeof(S.dir), "%s", dir) >= (int)sizeof(S.dir) ||
        snprintf(S.path, sizeof(S.path), "%s/%s", dir, IFACES_FILE) >= (int)sizeof(S.path))
        return false;
    S.trace = getenv("IRON_CHECK_IFACES_TRACE") != NULL;
    S.verify = mode && strcmp(mode, "verify") == 0;
    S.source = source;
    S.len = len;
    S.library = skip;
    if (!find_files()) return whole("the source is not files of a package");
    (void)store_load();
    return true;
}

void iron_check_ifaces_expect(void) {
    forget();
    iron_global_init_note(true);
    S.expected = true;
}

bool iron_check_ifaces_imports(const char *source, size_t skip, Iron_Arena *arena,
                               const char ***names) {
    if (!S.expected || S.found || !look(source, strlen(source), skip)) return false;
    S.found = true;
    if (!S.old.h) return false;
    typedef struct { uint64_t key; int value; } FileAt;
    FileAt *at = NULL;
    for (uint32_t i = 0; i < S.old.h->files; i++) hmput(at, S.old.files[i].text.a, (int)i);
    NameAt *seen = NULL;
    size_t before = (size_t)arrlen(*names);
    bool ok = true;
    for (ptrdiff_t i = 0; ok && i < arrlen(S.now); i++) {
        const Now *now = &S.now[i];
        ptrdiff_t h = hmgeti(at, now->digest.a);
        const File *f = h >= 0 ? &S.old.files[at[h].value] : NULL;
        char *mine = NULL;
        const char *s = f ? S.old.bytes + f->import : NULL, *stop = f ? s + f->import_len : NULL;
        if (!f || f->text.b != now->digest.b) {
            if (ON("kept imports")) ok = imports_of(now, &mine);
            s = mine;
            stop = mine + arrlen(mine);
        }
        while (ok && s < stop) {
            const char *e = memchr(s, ' ', (size_t)(stop - s));
            if (!e) break;
            uint64_t name = iron_name_hash(s, (size_t)(e - s));
            if (hmgeti(seen, name) < 0) {
                hmput(seen, name, 1);
                const char *copy = iron_arena_strdup(arena, s, (size_t)(e - s));
                if (copy) arrput(*names, copy);
            }
            s = e + 1;
        }
        arrfree(mine);
    }
    hmfree(seen);
    hmfree(at);
    if (!ok) arrsetlen(*names, before);
    return ok;
}

bool iron_check_ifaces_begin(const char *source, size_t len, size_t library_len) {
    /* The library has been put in front of the files looked at already. */
    bool found = S.found && len - library_len == S.len - S.library;
    if (found) {
        ptrdiff_t by = (ptrdiff_t)((uintptr_t)(source + library_len) - (uintptr_t)(S.source + S.library));
        for (ptrdiff_t i = 0; i < arrlen(S.now); i++) {
            Now *now = &S.now[i];
            now->path = (const char *)((uintptr_t)now->path + (uintptr_t)by);
            now->marker = (const char *)((uintptr_t)now->marker + (uintptr_t)by);
            now->text = (const char *)((uintptr_t)now->text + (uintptr_t)by);
            now->end = (const char *)((uintptr_t)now->end + (uintptr_t)by);
        }
        S.source = source;
        S.len = len;
        S.library = library_len;
    } else {
        forget();
    }
    S.wrong = 0;
    const char *dir;
    int argc;
    char **argv;
    if (!iron_check_reuse_config(&S.config, &dir, &argc, &argv) || !usable_command(argc, argv) ||
        (!found && !look(source, len, library_len)))
        return false;
    S.open = true;
    iron_effects_note_closures(true);
    iron_module_uses_note(true);
    if (S.old.h && ON("command") &&
        (S.old.h->config.a != S.config.a || S.old.h->config.b != S.config.b))
        store_free();
    if (!S.old.h) return whole("no interfaces are kept");
    const char *why = find_changes();
    if (why) return whole(why);
    if (!make_slice()) return false;
    /* A changed file may import one that is not in the slice (resolve.c). */
    for (ptrdiff_t i = 0; i < arrlen(S.now); i++) {
        char path[PATH_MAX];
        if (S.now[i].path_len >= sizeof(path)) continue;
        memcpy(path, S.now[i].path, S.now[i].path_len);
        path[S.now[i].path_len] = '\0';
        iron_source_marker_add(path);
    }
    S.sliced = true;
    return true;
}

const char *iron_check_ifaces_slice(size_t *len) {
    *len = (size_t)arrlen(S.slice) - 1;
    /* Until the next call below. */
    iron_borrow_handles_say(ON("handles"), S.old.h->handles != 0);
    return S.slice;
}

/* Keeps the interfaces of all files, in their order: those just made, and the
 * old ones of the files the slice did not have. */
static void keep(void) {
    Maker m;
    memset(&m, 0, sizeof(m));
    arrsetcap(m.bytes, (S.old.h ? S.old.h->bytes : 0) + (size_t)arrlen(S.made.bytes));
    arrsetcap(m.words, (S.old.h ? S.old.h->words : 0) + (size_t)arrlen(S.made.words));
    for (ptrdiff_t i = 0; i < arrlen(S.now); i++) {
        if (S.now[i].made >= 0)
            add_file(&m, S.made.files, S.made.entries, S.made.words, S.made.bytes, S.now[i].made);
        else
            add_file(&m, S.old.files, S.old.entries, S.old.words, S.old.bytes, S.now[i].old);
    }
    store_save(&m);
    maker_free(&m);
}

/* Is what the slice reports what the program would? The type checker's errors
 * are, about code that is in full in the slice: they stand on declarations,
 * which an interface has as they are written. The rules after it stand on the
 * hint lines, which may say more than the bodies do, so a slice that breaks
 * one of those proves nothing. Neither does an error in or about an interface
 * (its place and text are not the file's), nor one that says which other name
 * of the program was meant: a slice does not have them all, so an undefined
 * name (E0200) is never taken from it. */
static bool reports_hold(const Iron_DiagList *diags) {
    static const int k_codes[] = {
        IRON_ERR_TYPE_MISMATCH, IRON_ERR_VAL_REASSIGN,
        IRON_ERR_NULLABLE_ACCESS, IRON_ERR_MISSING_IFACE_METHOD, IRON_ERR_GENERIC_CONSTRAINT,
        IRON_ERR_IMPORT_NOT_FOUND, IRON_ERR_RETURN_TYPE, IRON_ERR_ARG_COUNT, IRON_ERR_ARG_TYPE,
        IRON_ERR_NOT_CALLABLE, IRON_ERR_NO_SUCH_FIELD, IRON_ERR_NO_SUCH_METHOD,
        IRON_ERR_NUMERIC_CONVERSION, IRON_ERR_NONEXHAUSTIVE_MATCH, IRON_ERR_PATTERN_ARITY,
        IRON_ERR_MUT_CALL_ON_VAL, IRON_ERR_PARM_READ_ONLY,
        IRON_ERR_VAL_FIELD_REASSIGN, IRON_ERR_TYPE_MISMATCH_LITERAL, IRON_ERR_MISSING_RETURN,
        IRON_ERR_CROSS_MODULE_PRIVATE, IRON_ERR_NOT_STRINGABLE, IRON_ERR_IFACE_SIGNATURE,
        IRON_ERR_VOID_POSITION,
    };
    for (int i = 0; i < diags->count; i++) {
        const Iron_Diagnostic *d = &diags->items[i];
        bool known = false;
        for (size_t k = 0; !known && k < sizeof(k_codes) / sizeof(k_codes[0]); k++)
            known = d->level == IRON_DIAG_ERROR && d->code == k_codes[k];
        const char *const said[] = { d->span.filename, d->related_span.filename, d->message,
                                     d->suggestion, d->label, d->related_label, d->note };
        for (size_t k = 0; known && k < sizeof(said) / sizeof(said[0]); k++)
            known = !said[k] || (!strstr(said[k], ".iron-stub") && !strstr(said[k], "did you mean"));
        if (!known || d->step_count > 0) return false;
    }
    return true;
}

IronIfacesNext iron_check_ifaces_next(Iron_Program *program, const Iron_BorrowResult *borrow,
                                      const Iron_DiagList *diags) {
    const char *why = NULL;
    S.rounds++;
    iron_borrow_handles_say(false, false);
    if (!reports_hold(diags) && ON("reported")) why = "the slice has something to report";
    else if (iron_check_reuse_any_task() && ON("tasks")) why = "a changed function leads to a task";
    else why = make_ifaces(program, borrow, false);
    for (ptrdiff_t i = 0; !why && i < arrlen(S.now); i++) {
        const Now *now = &S.now[i];
        if (now->in)
            why = compare_file(now->old >= 0 ? &S.old.files[now->old] : NULL,
                               &S.made.files[now->made]);
    }
    if (!why && S.handles != (S.old.h->handles != 0) && ON("handles"))
        why = "the facts about handles matter now, or do not any more";
    if (!why && join_dirty()) {
        if (S.rounds >= 6) why = "it goes on and on";
        else if (make_slice()) return IRON_IFACES_AGAIN;
        S.sliced = false;
        if (why) (void)whole(why);
        return IRON_IFACES_WHOLE;
    }
    if (!why && ON("modules used") && import_unused()) why = "an import is not used";
    if (why) {
        (void)whole(why);
        S.sliced = false;
        return IRON_IFACES_WHOLE;
    }
    if (S.trace)
        fprintf(stderr, "check-ifaces: %s to report, %d rounds\n",
                diags->count > 0 ? "errors" : "nothing", S.rounds);
    S.clean = true;
    S.errors = diags->count;
    /* Interfaces are kept of a program without errors only. */
    if (!S.verify && diags->count == 0) keep();
    return IRON_IFACES_CLEAN;
}

/* Where the notes of a line of changes start: what is lent, held, given. */
static const char *notes_of(const char *s, const char *stop) {
    static const char *const k_notes[] = { " lends", " held", " gives", " passes", " while=" };
    for (; s < stop; s++)
        for (size_t i = 0; i < sizeof(k_notes) / sizeof(k_notes[0]); i++)
            if ((size_t)(stop - s) >= strlen(k_notes[i]) &&
                memcmp(s, k_notes[i], strlen(k_notes[i])) == 0)
                return s;
    return stop;
}

/* Past the declaration that spells the types of a line of changes, when the
 * text goes on with one. */
static const char *past_types(const char *s, const char *stop) {
    static const char k_types[] = "func __iron_changes_types_";
    size_t n = sizeof(k_types) - 1;
    while ((size_t)(stop - s) > n && memcmp(s, k_types, n) == 0)
        for (int line = 0; line < 2 && s < stop; line++) {
            const char *end = memchr(s, '\n', (size_t)(stop - s));
            s = end ? end + 1 : stop;
        }
    return s;
}

/* The item of a line of clashes that starts at *s, without its ";", and
 * *s past it. */
static size_t clash_item(const char **s, const char *stop, const char **item) {
    while (*s < stop && **s == ' ') (*s)++;
    *item = *s;
    const char *end = memchr(*s, ';', (size_t)(stop - *s));
    if (!end) end = stop;
    *s = end < stop ? end + 1 : stop;
    return (size_t)(end - *item);
}

/* Does the line of clashes x say what y does? An empty one is not there. What
 * is changed (`does`, `may`) counts when the line is `exact` only: a reader
 * goes by the line of changes for any other. */
static bool clashes_say(const char *x, const char *x_stop, const char *y, const char *y_stop) {
    static const char k_none[] = "//iron:clashes exact;";
    size_t xn = (size_t)(x_stop - x), yn = (size_t)(y_stop - y), k = 14, n;
    if (xn == yn && memcmp(x, y, xn) == 0) return true;
    if (yn == 0 && xn == sizeof(k_none) - 1 && memcmp(x, k_none, xn) == 0) return true;
    const char *item;
    for (const char *s = xn ? x + k : x; (n = clash_item(&s, x_stop, &item)) > 0;)
        if (n == 5 && memcmp(item, "exact", n) == 0) return false;
    for (const char *s = yn ? y + k : y; (n = clash_item(&s, y_stop, &item)) > 0;) {
        if ((n == 5 && memcmp(item, "exact", 5) == 0) ||
            (n > 5 && memcmp(item, "does ", 5) == 0) || (n > 4 && memcmp(item, "may ", 4) == 0))
            continue;
        bool said = false;
        const char *other;
        size_t on;
        for (const char *t = xn ? x + k : x; !said && (on = clash_item(&t, x_stop, &other)) > 0;)
            said = on == n && memcmp(other, item, n) == 0;
        if (!said) return false;
    }
    return true;
}

/* Does the interface x of a slice say what y does? It may say more: that a
 * function changes anything (`all unlisted`) where the program knows what, or
 * list no change as `exact` where the program does. The first names no types, so the
 * two then differ in the declaration that spells those of the line too. */
static bool says_it(const char *x, size_t xn, const char *y, size_t yn) {
    static const char k_changes[] = "//iron:changes ";
    const char *x_stop = x + xn, *y_stop = y + yn;
    bool wider = false;
    for (;;) {
        if (wider) {
            x = past_types(x, x_stop);
            y = past_types(y, y_stop);
        }
        if (x >= x_stop || y >= y_stop) break;
        const char *xl = memchr(x, '\n', (size_t)(x_stop - x));
        const char *yl = memchr(y, '\n', (size_t)(y_stop - y));
        if (!xl) xl = x_stop;
        if (!yl) yl = y_stop;
        static const char k_clashes[] = "//iron:clashes";
        bool xc = xl - x > 14 && memcmp(x, k_clashes, 14) == 0;
        bool yc = yl - y > 14 && memcmp(y, k_clashes, 14) == 0;
        if (xc || yc) {
            if (!clashes_say(x, xc ? xl : x, y, yc ? yl : y)) return false;
            if (xc) x = xl < x_stop ? xl + 1 : x_stop;
            if (yc) y = yl < y_stop ? yl + 1 : y_stop;
            continue;
        }
        const char *xs = x, *ys = y;
        size_t k = sizeof(k_changes) - 1;
        if ((size_t)(xl - x) > k + 3 && (size_t)(yl - y) > k && memcmp(x, k_changes, k) == 0 &&
            memcmp(y, k_changes, k) == 0 && memcmp(x + k, "all", 3) == 0) {
            const char *notes = notes_of(x, xl);
            static const char k_more[] = " unlisted";
            bool more = (size_t)(notes - x) >= sizeof(k_more) - 1 &&
                        memcmp(notes - (sizeof(k_more) - 1), k_more, sizeof(k_more) - 1) == 0;
            if (more) { wider = true; xs = notes; ys = notes_of(y, yl); }
        }
        if (xl - xs != yl - ys || memcmp(xs, ys, (size_t)(xl - xs)) != 0) return false;
        x = xl < x_stop ? xl + 1 : x_stop;
        y = yl < y_stop ? yl + 1 : y_stop;
    }
    return x == x_stop && y == y_stop;
}

/* A verifying check: what the slice said against what the program says. */
static void verify(const Iron_DiagList *diags, Maker *sliced, const char *why) {
    if (S.errors > 0) {
        if (diags->count == S.errors) return;
        fprintf(stderr, "check-ifaces: WRONG: the slice reports %d errors, the program %d\n",
                S.errors, diags->count);
        S.wrong++;
        return;
    }
    if (diags->count > 0 || why) {
        fprintf(stderr, "check-ifaces: WRONG: the slice had nothing to report: %s\n",
                why ? why : "the program has");
        S.wrong++;
        return;
    }
    for (ptrdiff_t i = 0; i < arrlen(sliced->files); i++) {
        const File *a = &sliced->files[i], *b = NULL;
        for (ptrdiff_t k = 0; !b && k < arrlen(S.made.files); k++)
            if (S.made.files[k].path_len == a->path_len &&
                memcmp(S.made.bytes + S.made.files[k].path, sliced->bytes + a->path,
                       a->path_len) == 0)
                b = &S.made.files[k];
        bool same = b && b->entry_count == a->entry_count;
        for (uint32_t k = 0; same && k < a->entry_count; k++) {
            const Entry *x = &sliced->entries[a->entry + k], *y = &S.made.entries[b->entry + k];
            if (x->flags == y->flags && says_it(sliced->bytes + x->text, x->text_len,
                                                S.made.bytes + y->text, y->text_len))
                continue;
            fprintf(stderr, "check-ifaces: DIFFERS: in the slice\n%.*sin the program\n%.*s",
                    (int)x->text_len, sliced->bytes + x->text, (int)y->text_len,
                    S.made.bytes + y->text);
            S.wrong++;
        }
        if (!same) {
            fprintf(stderr, "check-ifaces: DIFFERS: %.*s\n", (int)a->path_len,
                    sliced->bytes + a->path);
            S.wrong++;
        }
    }
}

void iron_check_ifaces_whole(Iron_Program *program, const Iron_BorrowResult *borrow,
                             const Iron_DiagList *diags) {
    if (!S.open) return;
    Maker sliced = S.made;
    memset(&S.made, 0, sizeof(S.made));
    S.sliced = false;
    const char *why = NULL;
    if (diags->count > 0 && ON("nothing reported")) why = "it has something to report";
    else if (!program) why = "there is no program";
    else if (iron_check_reuse_any_task() && ON("tasks")) why = "a function leads to a task";
    else why = make_ifaces(program, borrow, true);
    if (S.verify && S.clean) verify(diags, &sliced, why);
    maker_free(&sliced);
    if (why) {
        if (S.trace) fprintf(stderr, "check-ifaces: nothing kept: %s\n", why);
        return;
    }
    keep();
    if (S.trace)
        fprintf(stderr, "check-ifaces: kept %d interfaces of %d files\n",
                (int)arrlen(S.made.entries), (int)arrlen(S.made.files));
}

bool iron_check_ifaces_verifying(void) { return S.verify; }

bool iron_check_ifaces_end(void) {
    bool ok = S.wrong == 0;
    forget();
    S.wrong = 0;
    return ok;
}

#else

bool iron_check_ifaces_begin(const char *source, size_t len, size_t library_len) {
    (void)source; (void)len; (void)library_len;
    return false;
}
const char *iron_check_ifaces_slice(size_t *len) { *len = 0; return NULL; }
IronIfacesNext iron_check_ifaces_next(Iron_Program *program, const Iron_BorrowResult *borrow,
                                      const Iron_DiagList *diags) {
    (void)program; (void)borrow; (void)diags;
    return IRON_IFACES_WHOLE;
}
void iron_check_ifaces_whole(Iron_Program *program, const Iron_BorrowResult *borrow,
                             const Iron_DiagList *diags) {
    (void)program; (void)borrow; (void)diags;
}
bool iron_check_ifaces_end(void) { return true; }
bool iron_check_ifaces_verifying(void) { return false; }
void iron_check_ifaces_expect(void) {}
bool iron_check_ifaces_imports(const char *source, size_t skip, Iron_Arena *arena,
                               const char ***names) {
    (void)source; (void)skip; (void)arena; (void)names;
    return false;
}

#endif
