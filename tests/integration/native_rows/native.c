/* The C side of native_rows.py: functions that know lists only as whole
 * elements behind `items`, as every hand-written native does. */
#include <string.h>

/* (The runtime header first: the other one needs its declarations.) */
#include "runtime/iron_runtime.h"
#include "runtime/iron_intrinsics.h"

/* (No word about columns: neither has the header of a binding.) */
#define LIST(T, name) typedef struct { T *items; int64_t count, capacity; uint16_t align; } name

typedef struct { int64_t x; float y; int64_t z; } P;
LIST(P, Ps);
LIST(Ps, Pss);
typedef struct { Iron_String name; Ps ps; } Holder;
LIST(Holder, Holders);
typedef struct { uint32_t len; Ps data[2]; } Pair;
typedef struct { Ps value; bool has_value; } Maybe;
typedef struct { Ps v0; int64_t v1; } Counted;
typedef struct { int tag; union { char none; struct { Ps _0; int64_t _1; } some; } data; } Slot;
typedef struct Node Node;
LIST(Node, Nodes);
struct Node { int64_t id; Iron_String name; Nodes kids; struct { int64_t value; bool has_value; } mark; };

int64_t rowSum(Ps ps) {
    int64_t s = 0;
    for (int64_t i = 0; i < ps.count; i++)
        s = s * 7 + ps.items[i].x * 100 + ps.items[i].z + (int64_t)(ps.items[i].y * 2);
    return s;
}
int64_t rowNamed(const char *name, Ps ps, bool twice, float add) {
    return (int64_t)strlen(name) + rowSum(ps) * (twice ? 2 : 1) + (int64_t)add;
}
/* Writes through a list it is lent: the caller sees it, in either layout. */
void rowBump(Ps ps) {
    for (int64_t i = 0; i < ps.count; i += 2) ps.items[i].x += 1000;
}
int64_t rowPair(Ps a, Ps b) { return rowSum(a) - rowSum(b); }
int64_t rowNested(Pss pss) {
    int64_t s = 0;
    for (int64_t i = 0; i < pss.count; i++) s = s * 3 + rowSum(pss.items[i]);
    return s;
}
int64_t rowMaybe(Maybe m) { return m.has_value ? rowSum(m.value) : -1; }
int64_t rowCounted(Counted c) { return rowSum(c.v0) * c.v1; }
int64_t rowHeld(Holder h) { return rowSum(h.ps); }
int64_t rowHolders(Holders hs) {
    int64_t s = 0;
    for (int64_t i = 0; i < hs.count; i++) {
        s = s * 3 + rowSum(hs.items[i].ps);
        hs.items[i].ps.items[0].x = 77;
    }
    return s;
}
int64_t rowFixed(Pair p) {
    int64_t s = 0;
    for (uint32_t i = 0; i < p.len; i++) s = s * 3 + rowSum(p.data[i]);
    return s;
}
int64_t rowBounded(Pair p) { return rowFixed(p); }
int64_t rowSlot(Slot s) { return s.tag == 1 ? rowSum(s.data.some._0) + s.data.some._1 : -1; }
int64_t rowTree(Nodes ns) {
    int64_t s = 0;
    for (int64_t i = 0; i < ns.count; i++)
        s = s * 5 + ns.items[i].id + (ns.items[i].mark.has_value ? ns.items[i].mark.value : 0) +
            10 * rowTree(ns.items[i].kids);
    return s;
}
/* What C makes is in rows, whatever the bytes it does not know say. */
static Ps made(int64_t n) {
    Ps ps;
    memset(&ps, 0xff, sizeof ps);
    ps.items = iron_mem_alloc((size_t)n * sizeof(P));
    ps.count = ps.capacity = n;
    ps.align = 0;
    for (int64_t i = 0; i < n; i++) ps.items[i] = (P){ i, (float)i, i };
    return ps;
}
Ps rowMake(int64_t n) { return made(n); }
Maybe rowMakeMaybe(int64_t n) {
    Maybe m;
    memset(&m, 0xff, sizeof m);
    m.value = made(n);
    m.has_value = true;
    return m;
}

/* The natives of the stand-in module `Rows` (see native_rows.py). */
typedef struct { float x, y; } V;
LIST(V, Vs);
LIST(Vs, Vss);
typedef struct { Iron_String name; Vs vs; } RowsOwner;

void Iron_rows_bump(Vs *l) { for (int64_t i = 0; i < l->count; i++) l->items[i].x += 100; }
void Iron_rows_grow(Vs *l, int64_t n) {
    for (int64_t i = 0; i < n; i++) {
        if (l->count == l->capacity) {
            int64_t c = l->capacity ? l->capacity * 2 : 4;
            l->items = IRON_LIST_REALLOC(V, l->align, l->items, (size_t)l->capacity * sizeof(V), (size_t)c * sizeof(V));
            l->capacity = c;
        }
        l->items[l->count++] = (V){ (float)i, (float)i };
    }
}
void Iron_rows_shrink(Vs *l, int64_t n) { l->count = n; }
void Iron_rows_replace(Vs *l) {
    iron_mem_free(l->items);
    Vs out;
    memset(&out, 0xff, sizeof out);
    out.align = 0;
    out.count = out.capacity = 2;
    out.items = iron_mem_alloc(2 * sizeof(V));
    out.items[0] = out.items[1] = (V){ 7, 8 };
    *l = out;
}
void Iron_rows_nested(Vss *l) {
    for (int64_t i = 0; i < l->count; i++) Iron_rows_bump(&l->items[i]);
    if (l->count == l->capacity) {
        int64_t c = l->capacity ? l->capacity * 2 : 4;
        l->items = IRON_LIST_REALLOC(Vs, l->align, l->items, (size_t)l->capacity * sizeof(Vs), (size_t)c * sizeof(Vs));
        l->capacity = c;
    }
    Vs more = { 0 };
    Iron_rows_grow(&more, 3);
    memset(&l->items[l->count], 0xff, sizeof(Vs));
    l->items[l->count] = more;
    l->count++;
}
void Iron_rows_owner(RowsOwner *o) { Iron_rows_grow(&o->vs, 9); }
void Iron_rows_one(V *v) { v->x += 1000; }
typedef struct { float id; Vs vs; } RowsFile;
float Iron_rows_lent(const RowsFile *f) {
    float s = f->id * 1000;
    for (int64_t i = 0; i < f->vs.count; i++) s = s + f->vs.items[i].x * (float)(i + 1);
    return s;
}
