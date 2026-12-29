/* name_index.c: see name_index.h. */
#include "util/name_index.h"

#include <stddef.h>
#include <stdlib.h>

#include "diagnostics/diagnostics.h"
#include "vendor/stb_ds.h"

typedef struct { int first, last; } NameRange;

struct Iron_NameIndex {
    struct { char *key; NameRange value; } *names;   /* stb_ds */
    int *next;   /* for each item, the next one with its name, or -1 */
};

Iron_NameIndex *iron_name_index_new(void) {
    Iron_NameIndex *ix = (Iron_NameIndex *)calloc(1, sizeof(*ix));
    if (!ix) iron_oom_abort("name_index.c:iron_name_index_new");
    return ix;
}

void iron_name_index_clear(Iron_NameIndex *ix) {
    shfree(ix->names);
    ix->names = NULL;
    arrsetlen(ix->next, 0);
}

void iron_name_index_free(Iron_NameIndex *ix) {
    if (!ix) return;
    shfree(ix->names);
    arrfree(ix->next);
    free(ix);
}

int iron_name_index_count(const Iron_NameIndex *ix) { return (int)arrlen(ix->next); }

void iron_name_index_add(Iron_NameIndex *ix, const char *name) {
    int item = (int)arrlen(ix->next);
    arrput(ix->next, -1);
    if (!name) return;
    ptrdiff_t at = shgeti(ix->names, name);
    if (at >= 0) {
        ix->next[ix->names[at].value.last] = item;
        ix->names[at].value.last = item;
        return;
    }
    NameRange range = { item, item };
    shput(ix->names, name, range);
}

int iron_name_index_first(Iron_NameIndex *ix, const char *name) {
    if (!name) return -1;
    ptrdiff_t at = shgeti(ix->names, name);
    return at >= 0 ? ix->names[at].value.first : -1;
}

int iron_name_index_next(const Iron_NameIndex *ix, int i) {
    return i >= 0 && i < (int)arrlen(ix->next) ? ix->next[i] : -1;
}
