#include "analyzer/method_index.h"
#include "vendor/stb_ds.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    char             *key;
    Iron_MethodDecl **value;   /* stb_ds array, declaration order */
} MethodBucket;

typedef struct {
    char             *key;
    Iron_ObjectDecl **value;   /* stb_ds array, declaration order */
} PatchBucket;

struct Iron_MethodIndex {
    MethodBucket *by_name;   /* "type\x1fmethod" */
    MethodBucket *by_type;   /* "type" */
    MethodBucket *inits;     /* "type" */
    PatchBucket  *patches;   /* target name */
    PatchBucket  *implementors;   /* interface name */
    int           indexed;   /* decls[0..indexed) are in the maps */
};

/* The key of type.method in buf, or a heap copy when it does not fit. */
static char *make_key(char *buf, size_t size, const char *type_name, const char *method_name) {
    size_t tl = strlen(type_name), ml = strlen(method_name);
    char *k = tl + ml + 2 <= size ? buf : (char *)malloc(tl + ml + 2);
    if (!k) return NULL;
    memcpy(k, type_name, tl);
    k[tl] = '\x1f';
    memcpy(k + tl + 1, method_name, ml + 1);
    return k;
}

static void add_method(MethodBucket **map, const char *key, Iron_MethodDecl *md) {
    MethodBucket *b = shgetp_null(*map, key);
    if (b) {
        arrput(b->value, md);
        return;
    }
    Iron_MethodDecl **list = NULL;
    arrput(list, md);
    shput(*map, key, list);
}

static void add_object(PatchBucket **map, const char *key, Iron_ObjectDecl *od) {
    PatchBucket *b = shgetp_null(*map, key);
    if (b) {
        /* An impl list that names an interface twice lists the object once. */
        if (arrlen(b->value) == 0 || b->value[arrlen(b->value) - 1] != od) arrput(b->value, od);
        return;
    }
    Iron_ObjectDecl **list = NULL;
    arrput(list, od);
    shput(*map, key, list);
}

static void index_decl(Iron_MethodIndex *index, Iron_Node *d) {
    if (!d) return;
    if (d->kind == IRON_NODE_OBJECT_DECL) {
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        for (int k = 0; k < od->implements_count; k++)
            if (od->implements_names[k]) add_object(&index->implementors, od->implements_names[k], od);
        const char *target = od->target_type_name ? od->target_type_name : od->name;
        if (od->is_patch && target) add_object(&index->patches, target, od);
        return;
    }
    if (d->kind != IRON_NODE_METHOD_DECL) return;
    Iron_MethodDecl *md = (Iron_MethodDecl *)d;
    if (!md->type_name || !md->method_name) return;
    char buf[256];
    char *k = make_key(buf, sizeof(buf), md->type_name, md->method_name);
    if (!k) return;
    /* A `copy` or `drop` block is not what a call of that name runs: an
     * object may have a method `copy` beside its block (#3323). */
    if (!md->is_copy && !md->is_drop) add_method(&index->by_name, k, md);
    if (k != buf) free(k);
    add_method(&index->by_type, md->type_name, md);
    if (md->is_init) add_method(&index->inits, md->type_name, md);
}

static void clear(Iron_MethodIndex *index) {
    for (ptrdiff_t i = 0; i < shlen(index->by_name); i++) arrfree(index->by_name[i].value);
    for (ptrdiff_t i = 0; i < shlen(index->by_type); i++) arrfree(index->by_type[i].value);
    for (ptrdiff_t i = 0; i < shlen(index->inits); i++) arrfree(index->inits[i].value);
    for (ptrdiff_t i = 0; i < shlen(index->patches); i++) arrfree(index->patches[i].value);
    for (ptrdiff_t i = 0; i < shlen(index->implementors); i++) arrfree(index->implementors[i].value);
    shfree(index->by_name);
    shfree(index->by_type);
    shfree(index->inits);
    shfree(index->patches);
    shfree(index->implementors);
    sh_new_strdup(index->by_name);
    sh_new_strdup(index->by_type);
    sh_new_strdup(index->inits);
    sh_new_strdup(index->patches);
    sh_new_strdup(index->implementors);
    index->indexed = 0;
}

Iron_MethodIndex *iron_method_index_new(Iron_Node **decls, int count) {
    Iron_MethodIndex *index = (Iron_MethodIndex *)calloc(1, sizeof(*index));
    if (!index) return NULL;
    sh_new_strdup(index->by_name);
    sh_new_strdup(index->by_type);
    sh_new_strdup(index->inits);
    sh_new_strdup(index->patches);
    sh_new_strdup(index->implementors);
    iron_method_index_sync(index, decls, count);
    return index;
}

void iron_method_index_sync(Iron_MethodIndex *index, Iron_Node **decls, int count) {
    if (!index) return;
    if (count < index->indexed) clear(index);
    for (int i = index->indexed; i < count; i++) index_decl(index, decls[i]);
    if (count > index->indexed) index->indexed = count;
}

static Iron_MethodDecl **bucket(MethodBucket *map, const char *key, int *count) {
    MethodBucket *b = shgetp_null(map, key);
    *count = b ? (int)arrlen(b->value) : 0;
    return b ? b->value : NULL;
}

Iron_MethodDecl **iron_method_index_methods(const Iron_MethodIndex *index, const char *type_name,
                                            const char *method_name, int *count) {
    int n = 0;
    Iron_MethodDecl **list = NULL;
    if (index && type_name && method_name) {
        char buf[256];
        char *k = make_key(buf, sizeof(buf), type_name, method_name);
        if (k) {
            list = bucket(index->by_name, k, &n);
            if (k != buf) free(k);
        }
    }
    if (count) *count = n;
    return list;
}

Iron_MethodDecl *iron_method_index_find(const Iron_MethodIndex *index, const char *type_name,
                                        const char *method_name, int *count) {
    int n = 0;
    Iron_MethodDecl **list = iron_method_index_methods(index, type_name, method_name, &n);
    if (count) *count = n;
    return n > 0 ? list[0] : NULL;
}

Iron_MethodDecl **iron_method_index_type_methods(const Iron_MethodIndex *index,
                                                 const char *type_name, int *count) {
    int n = 0;
    Iron_MethodDecl **list = index && type_name ? bucket(index->by_type, type_name, &n) : NULL;
    if (count) *count = n;
    return list;
}

Iron_MethodDecl **iron_method_index_inits(const Iron_MethodIndex *index, const char *type_name,
                                          int *count) {
    int n = 0;
    Iron_MethodDecl **list = index && type_name ? bucket(index->inits, type_name, &n) : NULL;
    if (count) *count = n;
    return list;
}

static Iron_ObjectDecl **objects(PatchBucket *map, const char *key, int *count) {
    PatchBucket *b = map && key ? shgetp_null(map, key) : NULL;
    if (count) *count = b ? (int)arrlen(b->value) : 0;
    return b ? b->value : NULL;
}

Iron_ObjectDecl **iron_method_index_patches(const Iron_MethodIndex *index, const char *target,
                                            int *count) {
    return objects(index ? index->patches : NULL, target, count);
}

Iron_ObjectDecl **iron_method_index_implementors(const Iron_MethodIndex *index,
                                                 const char *iface_name, int *count) {
    return objects(index ? index->implementors : NULL, iface_name, count);
}

bool iron_method_index_iface_may_mutate(const Iron_MethodIndex *index, const char *iface_name,
                                        const char *method_name) {
    bool any_impl = false;
    int on = 0;
    Iron_ObjectDecl **impls = iron_method_index_implementors(index, iface_name, &on);
    for (int i = 0; i < on; i++) {
        Iron_ObjectDecl *od = impls[i];
        const char *tn = od->is_patch ? od->target_type_name : od->name;
        int mn = 0;
        Iron_MethodDecl **ms = iron_method_index_methods(index, tn, method_name, &mn);
        for (int j = 0; j < mn; j++) {
            any_impl = true;
            if (!ms[j]->is_readonly && !ms[j]->is_pure) return true;
        }
    }
    /* No implementation to go by: the untiered signature may mutate. */
    return !any_impl;
}

void iron_method_index_free(Iron_MethodIndex *index) {
    if (!index) return;
    clear(index);
    shfree(index->by_name);
    shfree(index->by_type);
    shfree(index->inits);
    shfree(index->patches);
    shfree(index->implementors);
    free(index);
}

/* ── Objects by name ─────────────────────────────────────────────────────── */

typedef struct {
    char            *key;
    Iron_ObjectDecl *value;   /* the first one declared */
} ObjectEntry;

struct Iron_ObjectIndex {
    ObjectEntry *by_name;
    int          indexed;   /* decls[0..indexed) are in the map */
};

Iron_ObjectIndex *iron_object_index_new(Iron_Node **decls, int count) {
    Iron_ObjectIndex *index = (Iron_ObjectIndex *)calloc(1, sizeof(*index));
    if (!index) return NULL;
    sh_new_strdup(index->by_name);
    iron_object_index_sync(index, decls, count);
    return index;
}

void iron_object_index_sync(Iron_ObjectIndex *index, Iron_Node **decls, int count) {
    if (!index) return;
    if (count < index->indexed) {
        shfree(index->by_name);
        sh_new_strdup(index->by_name);
        index->indexed = 0;
    }
    for (int i = index->indexed; i < count; i++) {
        Iron_Node *d = decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
        if (od->is_patch || !od->name || shgeti(index->by_name, od->name) >= 0) continue;
        shput(index->by_name, od->name, od);
    }
    if (count > index->indexed) index->indexed = count;
}

Iron_ObjectDecl *iron_object_index_find(const Iron_ObjectIndex *index, const char *name) {
    if (!index || !name) return NULL;
    ObjectEntry *map = index->by_name;
    ObjectEntry *e = shgetp_null(map, name);
    return e ? e->value : NULL;
}

void iron_object_index_free(Iron_ObjectIndex *index) {
    if (!index) return;
    shfree(index->by_name);
    free(index);
}
