/* name_index.h: the functions of a module by name.
 *
 * An index over a list that grows at its end: `iron_name_index_add` takes
 * the name of the next item. Two items may have one name; they are found in
 * the order they were added. The names are not copied and must outlive the
 * index. An item without a name (NULL) counts but is never found. */
#ifndef IRON_NAME_INDEX_H
#define IRON_NAME_INDEX_H

typedef struct Iron_NameIndex Iron_NameIndex;

Iron_NameIndex *iron_name_index_new(void);
void            iron_name_index_free(Iron_NameIndex *ix);
void            iron_name_index_clear(Iron_NameIndex *ix);

void iron_name_index_add(Iron_NameIndex *ix, const char *name);
int  iron_name_index_count(const Iron_NameIndex *ix);

/* The first item of the name, and the one after item `i` that has the same
 * name; -1 when there is none. */
int iron_name_index_first(Iron_NameIndex *ix, const char *name);
int iron_name_index_next(const Iron_NameIndex *ix, int i);

#endif /* IRON_NAME_INDEX_H */
