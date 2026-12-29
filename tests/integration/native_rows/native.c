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

/* What C reaches without being given it by value (#3650). */
typedef struct { int64_t x, z; } Q;
LIST(Q, Qs);
LIST(Qs, Qss);
typedef struct { int64_t id; Qs qs; } Q1;
typedef struct { int64_t id; Q1 *in; } Q2;
typedef struct Tree Tree;
struct Tree { int tag; union { struct { Qs _0; } leaf; struct { Tree *_0; int64_t _1; } node; } data; };
typedef struct { int tag; union { void *source; Q1 one; } data; } Face;
typedef struct { Qs *ptr; int64_t len; } QView;

static int64_t qsum(Qs qs) {
    int64_t s = 0;
    for (int64_t i = 0; i < qs.count; i++) s = s * 100 + qs.items[i].x;
    return s;
}
static Qs qmade(void) {
    Qs qs;
    memset(&qs, 0xff, sizeof qs);        /* C need not know what is in the padding */
    qs.items = iron_mem_alloc(2 * sizeof(Q));
    qs.count = qs.capacity = 2;
    qs.align = 0;
    qs.items[0] = (Q){ 5, 50 };
    qs.items[1] = (Q){ 6, 60 };
    return qs;
}
int64_t behindPointer(Q1 *h) { h->qs.items[0].z = 77; return qsum(h->qs); }
int64_t behindHandle(Q1 *h) { return qsum(h->qs); }
int64_t behindMaybe(Q1 *h) { return h ? qsum(h->qs) : -1; }
int64_t behindWeak(Q1 *h) { return qsum(h->qs); }
int64_t behindTwo(Q2 h) { return qsum(h.in->qs); }
int64_t behindBox(Iron_FatPtr h) { return qsum(((Q1 *)h.addr)->qs); }
int64_t behindTree(Tree t) { return qsum(t.data.node._0->data.leaf._0); }
int64_t behindFace(Face f) { return qsum(f.data.one.qs); }
int64_t behindView(QView v) { return qsum(v.ptr[0]) * 10 + v.len; }
int64_t behindMap(struct { int64_t *keys; Qs *vals; uint8_t *st; int64_t count, used, cap; } m) {
    for (int64_t i = 0; i < m.cap; i++)
        if (m.st[i] == 1) return qsum(m.vals[i]);
    return -1;
}
int64_t behindVoid(void *p) { return qsum(*(Qs *)p); }
int64_t behindList(struct { Q1 **items; int64_t count, capacity; uint16_t align; } l) { return qsum(l.items[0]->qs); }
int64_t calledForList(Iron_Closure c) {
    Qs qs = ((Qs (*)(void *))c.fn)(c.env);
    int64_t s = qsum(qs);
    iron_mem_free(qs.items);
    return s;
}
int64_t calledWithList(Iron_Closure c) {
    Qs qs = qmade();
    int64_t s = ((int64_t (*)(void *, Qs))c.fn)(c.env, qs);
    iron_mem_free(qs.items);
    return s;
}
Q1 *madeBehind(void) {
    static Q1 h;
    h.id = 1;
    h.qs = qmade();
    return &h;
}

/* A run of elements that begins at the address of one (`Ptr.of`): the
 * functions are one, each for an element type of its own. */
static int64_t run(const Q *q, int64_t n) {
    int64_t s = 0;
    for (int64_t i = 0; i < n; i++) s = s * 100 + q[i].x;
    return s;
}
#define RUN(k) int64_t addressRun##k(const Q *q, int64_t n) { return run(q, n); }
RUN(0) RUN(1) RUN(2) RUN(3) RUN(4) RUN(5) RUN(6) RUN(7) RUN(8) RUN(9)
RUN(10) RUN(11) RUN(12) RUN(13) RUN(14)
int64_t addressField(const int64_t *x, int64_t n) { return run((const Q *)(const void *)x, n); }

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
