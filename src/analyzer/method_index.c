#include "analyzer/method_index.h"
#include "vendor/stb_ds.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    char            *key;     /* "type\x1fmethod" */
    Iron_MethodDecl *value;   /* the first in declaration order */
    int              count;
} MethodEntry;

struct Iron_MethodIndex {
    MethodEntry *map;   /* stb_ds string map */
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

Iron_MethodIndex *iron_method_index_new(Iron_Node **decls, int count) {
    Iron_MethodIndex *index = (Iron_MethodIndex *)calloc(1, sizeof(*index));
    if (!index) return NULL;
    sh_new_strdup(index->map);
    for (int i = 0; i < count; i++) {
        Iron_Node *d = decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *md = (Iron_MethodDecl *)d;
        if (!md->type_name || !md->method_name) continue;
        char buf[256];
        char *k = make_key(buf, sizeof(buf), md->type_name, md->method_name);
        if (!k) continue;
        MethodEntry *e = shgetp_null(index->map, k);
        if (e) {
            e->count++;
        } else {
            MethodEntry fresh = { k, md, 1 };
            shputs(index->map, fresh);
        }
        if (k != buf) free(k);
    }
    return index;
}

Iron_MethodDecl *iron_method_index_find(const Iron_MethodIndex *index, const char *type_name,
                                        const char *method_name, int *count) {
    if (count) *count = 0;
    if (!index || !type_name || !method_name) return NULL;
    char buf[256];
    char *k = make_key(buf, sizeof(buf), type_name, method_name);
    if (!k) return NULL;
    MethodEntry *map = index->map;
    MethodEntry *e = shgetp_null(map, k);
    if (k != buf) free(k);
    if (!e) return NULL;
    if (count) *count = e->count;
    return e->value;
}

void iron_method_index_free(Iron_MethodIndex *index) {
    if (!index) return;
    shfree(index->map);
    free(index);
}
