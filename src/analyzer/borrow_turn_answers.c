/* borrow_turn_answers.c: may all that two turns assumed be so at once? See
 * borrow_turn_answers.h, and "Two answers about one number" in
 * docs/dev/BORROW-CHECK.md. */
#include "analyzer/borrow_turn_answers.h"
#include "analyzer/borrow_turn_library.h"
#include "analyzer/borrow_turn_numbers.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "util/arena.h"
#include "vendor/stb_ds.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum {
    NEAR_MAX = 1 << 30, /* what is added where wrapping is not weighed (stays_whole) */
    DEPTH_MAX = 16,     /* sums in each other */
    PLACES_MAX = 6,     /* that are looked at together */
    CLAIMS_MAX = 80,
    NODES_MAX = 128,
    WHOLE_MAX = 256,    /* values between two bounds that are all tried */
    TRIED_FROM = -8,    /* and those of a place with no such bounds, */
    TRIED_TO = 140,     /* (there are 64 turns, and halves are asked about) */
    TRIED_MAX = 512,
    TEXT_MAX = 256      /* bytes of a string that is tried */
};

static const long long LENGTH_MAX = 1ll << 48;   /* of a list, in memory */

static bool is_place(Iron_TermKind k) { return k == IRON_TERM_NUMBER || k == IRON_TERM_LENGTH || k == IRON_TERM_FLAG || k == IRON_TERM_WORD || k == IRON_TERM_REAL; }

/* The bits of a `Float` are in the order of the numbers, and backwards for those below 0. */
long long iron_turn_number_of(double is) {
    long long bits;
    if (is == 0) is = 0;   /* (and not -0.0) */
    memcpy(&bits, &is, sizeof(bits));
    return bits < 0 ? LLONG_MIN - bits : bits;
}

double iron_turn_real_at(long long n) {
    double is;
    const long long bits = n < 0 ? LLONG_MIN - n : n;
    memcpy(&is, &bits, sizeof(is));
    return is;
}

static bool places_in(const Iron_TurnTermOf *terms, uint64_t of, uint64_t **places, int depth) {
    Iron_TurnTermOf *all = (Iron_TurnTermOf *)terms;   /* (a look-up keeps its result there) */
    const ptrdiff_t at = of && depth <= DEPTH_MAX ? hmgeti(all, of) : -1;
    if (at < 0) return false;
    const Iron_TurnTerm t = all[at].value;
    if (t.kind == IRON_TERM_CONSTANT) return true;
    if (t.kind == IRON_TERM_SUM) return places_in(terms, t.a, places, depth + 1) && places_in(terms, t.b, places, depth + 1);
    if (t.kind == IRON_TERM_CALL)
        return places_in(terms, t.a, places, depth + 1) && (!t.b || places_in(terms, t.b, places, depth + 1)) && (!t.c || places_in(terms, t.c, places, depth + 1));
    if (!is_place(t.kind)) return false;
    for (ptrdiff_t i = 0; i < arrlen(*places); i++)
        if ((*places)[i] == of) return true;
    arrput(*places, of);
    return true;
}

bool iron_turn_term_places(const Iron_TurnTermOf *terms, uint64_t of, uint64_t **places) { return places_in(terms, of, places, 0); }

bool iron_turn_term_only_rest(const Iron_TurnTermOf *terms, uint64_t of, uint64_t place) {
    Iron_TurnTermOf *all = (Iron_TurnTermOf *)terms;   /* (a look-up keeps its result there) */
    const ptrdiff_t at = hmgeti(all, of);
    if (at < 0 || of == place) return of != place;
    const Iron_TurnTerm t = all[at].value;
    if (t.kind == IRON_TERM_CALL) {
        uint64_t *in = NULL;
        bool has = !places_in(terms, of, &in, 0);
        for (ptrdiff_t i = 0; i < arrlen(in); i++) has |= in[i] == place;
        arrfree(in);
        return !has;
    }
    if (t.kind != IRON_TERM_SUM) return true;
    return (t.op == IRON_TOK_PERCENT && t.a == place) || (iron_turn_term_only_rest(terms, t.a, place) && iron_turn_term_only_rest(terms, t.b, place));
}

/* ── What is tried ───────────────────────────────────────────────────────── */

typedef struct { uint64_t key; Iron_TurnTerm t; int a, b, c, place; } Node;   /* `place`: which one it is, -1 */

/* `text`: of a string, where that is known; `rough`: of a `Float`, its last digits are not. */
typedef struct { long long n; const char *text; bool rough; } Value;

typedef struct {
    uint64_t  key;
    Iron_TermKind kind;
    long long low, high;   /* what the claims leave of it */
    Value    *tried;       /* stb_ds */
    bool      whole;       /* these are all that it could be */
    Value     now;
} Tried;

typedef struct {
    Node            nodes[NODES_MAX];
    int             node_count;
    Tried           places[PLACES_MAX];
    int             place_count;
    int             of[CLAIMS_MAX];      /* the node of each claim */
    int             last[CLAIMS_MAX];    /* and the last of the places it is about; -1: none */
    int             only[CLAIMS_MAX];    /* the place when it is about one alone; -1 */
    const Iron_TurnClaim *claims;
    int             count;
    const Iron_TurnPinned *pinned;
    int             pinned_count;
    long long      *left;
    Iron_Arena     *arena;   /* of the texts */
    bool            calls;   /* a function of the library is called */
    bool            unsure;  /* something could not be calculated here, though the program does */
    bool            loose;   /* `x % 3` is any number from -2 to 2, whatever `x` is */
} Search;

/* A new place, from `low` to `high`; -1: there are too many. */
static int place_add(Search *s, uint64_t key, Iron_TermKind kind, long long low, long long high) {
    if (s->place_count == PLACES_MAX) return -1;
    s->places[s->place_count] = (Tried){ .key = key, .kind = kind, .low = low, .high = high };
    return s->place_count++;
}

static int node_of(Search *s, Iron_TurnTermOf *terms, uint64_t key) {
    for (int i = 0; i < s->pinned_count; i++)
        if (s->pinned[i].key == key && s->pinned[i].as) {
            key = s->pinned[i].as;
            break;
        }
    for (int i = 0; i < s->node_count; i++)
        if (s->nodes[i].key == key) return i;
    const ptrdiff_t at = hmgeti(terms, key);
    if (at < 0) return -1;
    Node n = { .key = key, .t = terms[at].value, .a = -1, .b = -1, .c = -1, .place = -1 };
    for (int i = 0; i < s->pinned_count && is_place(n.t.kind) && n.t.kind != IRON_TERM_WORD; i++)
        if (s->pinned[i].key == key && !s->pinned[i].as) n.t = (Iron_TurnTerm){ .kind = IRON_TERM_CONSTANT, .n = s->pinned[i].n, .type = n.t.kind == IRON_TERM_REAL ? n.t.type : NULL };
    const bool sum = n.t.kind == IRON_TERM_SUM;
    const ptrdiff_t by = sum ? hmgeti(terms, n.t.b) : -1;
    const long long k = by >= 0 && terms[by].value.kind == IRON_TERM_CONSTANT ? terms[by].value.n : 0;
    if (sum && s->loose && n.t.op == IRON_TOK_PERCENT && k > 0 && k <= WHOLE_MAX / 2) {
        n.place = place_add(s, key, IRON_TERM_NUMBER, 1 - k, k - 1);
        n.t = (Iron_TurnTerm){ .kind = IRON_TERM_NUMBER, .type = n.t.type };
        if (n.place < 0) return -1;
    } else if (sum) {
        n.a = node_of(s, terms, n.t.a);
        n.b = node_of(s, terms, n.t.b);
        if (n.a < 0 || n.b < 0) return -1;
    } else if (n.t.kind == IRON_TERM_CALL) {
        s->calls = true;
        n.a = node_of(s, terms, n.t.a);
        if (n.t.b) n.b = node_of(s, terms, n.t.b);
        if (n.t.c) n.c = node_of(s, terms, n.t.c);
        if (n.a < 0 || (n.t.b && n.b < 0) || (n.t.c && n.c < 0)) return -1;
    } else if (is_place(n.t.kind)) {
        const bool flag = n.t.kind == IRON_TERM_FLAG;
        n.place = place_add(s, key, n.t.kind, flag || n.t.kind == IRON_TERM_LENGTH ? 0 : LLONG_MIN, flag ? 1 : n.t.kind == IRON_TERM_LENGTH && !((n.t.part == IRON_PART_ANY || n.t.part == IRON_PART_OUTSIDE) && n.t.type) ? LENGTH_MAX : LLONG_MAX);   /* (a clock may say more) */
        if (n.place < 0) return -1;
        for (int end = 0; end < 2 && n.t.part == IRON_PART_OUTSIDE; end++) {
            const ptrdiff_t is = hmgeti(terms, end ? n.t.b : n.t.a);
            if (is >= 0 && terms[is].value.kind == IRON_TERM_CONSTANT) *(end ? &s->places[n.place].high : &s->places[n.place].low) = terms[is].value.n;
        }
    }
    if (s->node_count == NODES_MAX) return -1;
    s->nodes[s->node_count] = n;
    return s->node_count++;
}

/* The places of the node, a bit for each. */
static unsigned about(const Search *s, int node) {
    if (node < 0) return 0;
    const Node *n = &s->nodes[node];
    if (n->place >= 0) return 1u << n->place;
    return about(s, n->a) | about(s, n->b) | about(s, n->c);
}

static bool is_real(const Node *n) { return n->t.type && iron_type_is_float(n->t.type); }
static bool is_text(const Node *n) { return n->t.type && n->t.type->kind == IRON_TYPE_STRING; }
static bool is_small(const Node *n) { return n->t.type && n->t.type->kind == IRON_TYPE_FLOAT32; }

static Value of_text(const char *text) { return (Value){ .n = (long long)(iron_turn_text_key(text, strlen(text)) >> 2), .text = text }; }

static Iron_LibraryValue for_library(const Node *of, Value v) {
    if (is_text(of)) return (Iron_LibraryValue){ .is = v.text ? IRON_LIBRARY_TEXT : IRON_LIBRARY_NOTHING, .text = v.text };
    if (is_real(of)) return (Iron_LibraryValue){ .is = IRON_LIBRARY_REAL, .real = iron_turn_real_at(v.n), .rough = v.rough };
    return (Iron_LibraryValue){ .is = IRON_LIBRARY_NUMBER, .n = v.n };
}

/* `T(x)`. */
static Iron_LibraryValue converted(const Node *to, Iron_LibraryValue x) {
    Iron_LibraryValue is = x;
    if (is_real(to)) {
        is.real = x.is == IRON_LIBRARY_REAL ? x.real : (double)x.n;
        is.is = x.is == IRON_LIBRARY_TEXT ? IRON_LIBRARY_NOTHING : x.is ? IRON_LIBRARY_REAL : x.is;
    } else if (x.is == IRON_LIBRARY_NUMBER) {
        if (!iron_turn_converted(x.n, to->t.type, &is.n)) is.is = IRON_LIBRARY_NOTHING;
    } else if (x.is == IRON_LIBRARY_REAL) {
        is.is = fabs(x.real) < 9e18 && !x.rough && iron_turn_fits(to->t.type, (long long)x.real) ? IRON_LIBRARY_NUMBER : IRON_LIBRARY_NOTHING;
        if (is.is) is.n = (long long)x.real;
    } else is.is = IRON_LIBRARY_NOTHING;
    return is;
}

/* `a` with `b` after it. */
static Iron_LibraryValue put_after(Search *s, Iron_LibraryValue a, Iron_LibraryValue b) {
    char digits[32];
    if (b.is == IRON_LIBRARY_NUMBER) {
        snprintf(digits, sizeof(digits), "%lld", b.n);
        b.text = digits;
    }
    if (a.is != IRON_LIBRARY_TEXT || !b.text || strlen(a.text) + strlen(b.text) > TEXT_MAX) return (Iron_LibraryValue){ .is = IRON_LIBRARY_NOTHING };
    char text[TEXT_MAX + 1];
    const size_t n = strlen(a.text), more = strlen(b.text);
    memcpy(text, a.text, n);
    memcpy(text + n, b.text, more);
    a.text = iron_arena_strdup(s->arena, text, n + more);
    a.is = a.text ? IRON_LIBRARY_TEXT : IRON_LIBRARY_NOTHING;
    return a;
}

static bool value_of(Search *s, int node, Value *v);

static bool value_of_call(Search *s, const Node *at, Value *v) {
    const int of[3] = { at->a, at->b, at->c };
    Iron_LibraryValue has[3] = { { .is = IRON_LIBRARY_NOTHING }, { .is = IRON_LIBRARY_NOTHING }, { .is = IRON_LIBRARY_NOTHING } }, is;
    int count = 0;
    for (; count < 3 && of[count] >= 0; count++) {
        Value x;
        if (!value_of(s, of[count], &x)) return false;
        has[count] = for_library(&s->nodes[of[count]], x);
    }
    const char *name = at->t.path;
    if (strcmp(name, IRON_CALL_CAST) == 0) is = converted(at, has[0]);
    else if (strcmp(name, IRON_CALL_TEXT) == 0) is = put_after(s, has[0], has[1]);
    else if (strcmp(name, IRON_CALL_MINUS) == 0) {
        is = has[0];
        if (is.is == IRON_LIBRARY_REAL) is.real = -is.real;
        else if (is.is != IRON_LIBRARY_NUMBER || !iron_turn_changed_sign(has[0].n, at->t.type, &is.n)) is.is = IRON_LIBRARY_NOTHING;
    } else if (strncmp(name, "Math.", 5) == 0) is = iron_turn_math(name + 5, has, count);
    else if (has[0].is == IRON_LIBRARY_TEXT) is = iron_turn_text(name, has[0].text, has + 1, count - 1, TEXT_MAX, s->arena);
    else is = (Iron_LibraryValue){ .is = IRON_LIBRARY_NOTHING };
    if (is.is == IRON_LIBRARY_TEXT) *v = of_text(is.text);
    else if (is.is == IRON_LIBRARY_REAL) *v = (Value){ .n = iron_turn_number_of(is_small(at) ? (double)(float)is.real : is.real), .rough = is.rough };
    else *v = (Value){ .n = is.n };
    if (is.is == IRON_LIBRARY_NOTHING || is.is == IRON_LIBRARY_LIST) s->unsure = true;
    return !s->unsure;
}

static bool value_of_reals(Search *s, const Node *at, Value x, Value y, Value *v) {
    const double a = iron_turn_real_at(x.n), b = iron_turn_real_at(y.n);
    double is = at->t.op == IRON_TOK_PLUS ? a + b : at->t.op == IRON_TOK_MINUS ? a - b : at->t.op == IRON_TOK_STAR ? a * b : at->t.op == IRON_TOK_SLASH && b != 0 ? a / b : HUGE_VAL;
    if (is_small(at)) is = is > -(double)FLT_MAX && is < (double)FLT_MAX ? (double)(float)is : HUGE_VAL;
    const bool rough = x.rough || y.rough;
    s->unsure |= !isfinite(is) || (rough && fabs(is) < fmax(fabs(a), fabs(b)) / 16);
    *v = (Value){ .n = iron_turn_number_of(is), .rough = rough };
    return !s->unsure;
}

static bool value_of(Search *s, int node, Value *v) {
    const Node *at = &s->nodes[node];
    if (at->place >= 0) *v = s->places[at->place].now;
    else if (at->t.kind == IRON_TERM_CALL) return value_of_call(s, at, v);
    else if (at->a < 0) *v = (Value){ .n = at->t.n, .text = is_text(at) ? at->t.path : NULL, .rough = is_real(at) && at->t.op };
    else {
        Value x, y;
        if (!value_of(s, at->a, &x) || !value_of(s, at->b, &y)) return false;
        if (x.rough || y.rough) {
            const double a = iron_turn_real_at(x.n), b = iron_turn_real_at(y.n);
            if (fabs(a - b) <= 1e-9 * fmax(fabs(a), fabs(b)) + 1e-12) return !(s->unsure = true);
        }
        *v = (Value){ .n = 0 };
        if (at->t.op == IRON_TOK_EQUALS) v->n = x.n == y.n;
        else if (at->t.op == IRON_TOK_LESS) v->n = x.n < y.n;
        else if (is_real(at)) return value_of_reals(s, at, x, y, v);
        else return iron_turn_calculated(at->t.op, x.n, y.n, at->t.type, &v->n);
    }
    return true;
}

/* Is the claim right for what the places have now? A sum that cannot be
 * calculated, `n / 0`, ends the program. */
static bool right(Search *s, int claim) {
    const Iron_TurnClaim *c = &s->claims[claim];
    Value v;
    const bool unsure = s->unsure;
    s->unsure = false;
    const bool told = value_of(s, s->of[claim], &v);
    s->unsure |= unsure;
    if (!told) return false;
    const bool is = c->op == IRON_TOK_EQUALS ? v.n == c->n : c->op == IRON_TOK_LESS ? v.n < c->n : c->op == IRON_TOK_GREATER ? v.n > c->n : v.n != 0;
    return is == c->value;
}

/* ── Bounds ──────────────────────────────────────────────────────────────── */

/* `LLONG_MIN` and `LLONG_MAX` say that there is no bound; what goes past them
 * is one of the two. */
static long long plus(long long bound, long long by) {
    long long n;
    if (bound == LLONG_MIN || bound == LLONG_MAX) return bound;
    return __builtin_add_overflow(bound, by, &n) ? (by < 0 ? LLONG_MIN : LLONG_MAX) : n;
}

/* (`by` is more than none) */
static long long times(long long bound, long long by) {
    long long n;
    if (bound == LLONG_MIN || bound == LLONG_MAX) return bound;
    return __builtin_mul_overflow(bound, by, &n) ? (bound < 0 ? LLONG_MIN : LLONG_MAX) : n;
}

/* `k - bound`, the bound of the other end. */
static long long from(long long k, long long bound) {
    long long n;
    if (bound == LLONG_MIN) return LLONG_MAX;
    if (bound == LLONG_MAX) return LLONG_MIN;
    return __builtin_sub_overflow(k, bound, &n) ? (bound < 0 ? LLONG_MAX : LLONG_MIN) : n;
}

/* From where to where the node is, for what its places may be; false when it may
 * wrap on the way. */
static bool span(const Search *s, int node, long long *low, long long *high) {
    const Node *n = &s->nodes[node];
    if (n->place >= 0 || n->a < 0) {
        *low = n->place >= 0 ? s->places[n->place].low : n->t.n;
        *high = n->place >= 0 ? s->places[n->place].high : n->t.n;
        return true;
    }
    long long a, b, c, d;
    if (n->t.kind == IRON_TERM_CALL || is_real(n)) return false;
    if (!span(s, n->a, &a, &b) || !span(s, n->b, &c, &d)) return false;
    switch (n->t.op) {
        case IRON_TOK_PLUS:  return !__builtin_add_overflow(a, c, low) && !__builtin_add_overflow(b, d, high);
        case IRON_TOK_MINUS: return !__builtin_sub_overflow(a, d, low) && !__builtin_sub_overflow(b, c, high);
        case IRON_TOK_STAR: {
            long long at[4];
            if (__builtin_mul_overflow(a, c, &at[0]) || __builtin_mul_overflow(a, d, &at[1]) || __builtin_mul_overflow(b, c, &at[2]) || __builtin_mul_overflow(b, d, &at[3])) return false;
            *low = *high = at[0];
            for (int i = 1; i < 4; i++) *low = at[i] < *low ? at[i] : *low, *high = at[i] > *high ? at[i] : *high;
            return true;
        }
        default: return false;
    }
}

/* May it be said of the sum that it does not wrap? A seed that is multiplied for a
 * hash does. Of `n + 1` it is not weighed that `n` may be the last number that there
 * is (as in Val.from), and as many turns as a product that wrapped are in no program. */
static bool stays_whole(const Search *s, const Node *n, long long k, bool turns) {
    long long low, high;
    if (span(s, (int)(n - s->nodes), &low, &high)) return true;
    const bool small = k >= -NEAR_MAX && k <= NEAR_MAX;
    if (n->t.op == IRON_TOK_STAR) return small && turns;
    return small && (turns || n->t.type->kind == IRON_TYPE_INT);
}

/* The node is from `low` to `high`: what does that say of the place that it is
 * calculated from? `turns`: there are more turns than that. */
static void bounds(Search *s, int node, long long low, long long high, bool turns) {
    const Node *n = &s->nodes[node];
    if (n->place >= 0) {
        Tried *p = &s->places[n->place];
        p->low = low > p->low ? low : p->low;
        p->high = high < p->high ? high : p->high;
        return;
    }
    /* (A small number wraps soon.) */
    if (n->a < 0 || n->t.kind == IRON_TERM_CALL || is_real(n) || (low == LLONG_MIN && high == LLONG_MAX) || !n->t.type || !iron_turn_fits(n->t.type, LLONG_MIN)) return;
    const Node *a = &s->nodes[n->a], *b = &s->nodes[n->b];
    const bool first = b->t.kind == IRON_TERM_CONSTANT;
    if (first == (a->t.kind == IRON_TERM_CONSTANT)) return;
    const int of = first ? n->a : n->b, op = n->t.op;
    const long long k = first ? b->t.n : a->t.n;
    if (k == LLONG_MIN || (op != IRON_TOK_SLASH && !stays_whole(s, n, k, turns))) return;
    if (op == IRON_TOK_PLUS) bounds(s, of, plus(low, -k), plus(high, -k), turns);
    else if (op == IRON_TOK_MINUS && first) bounds(s, of, plus(low, k), plus(high, k), turns);
    else if (op == IRON_TOK_MINUS) bounds(s, of, from(k, high), from(k, low), turns);
    else if (op == IRON_TOK_STAR && k > 0) {
        /* (the least with `x * k >= low`, and the most with `x * k <= high`) */
        bounds(s, of, low == LLONG_MIN ? low : low / k + (low > 0 && low % k != 0), high == LLONG_MAX ? high : high / k - (high < 0 && high % k != 0), turns);
    } else if (op == IRON_TOK_SLASH && first && k > 0) {
        /* (`/` goes towards zero) */
        bounds(s, of, low > 0 ? times(low, k) : plus(times(low, k), 1 - k), high < 0 ? times(high, k) : plus(times(high, k), k - 1), turns);
    }
}

static void bounds_of(Search *s, int claim) {
    const Iron_TurnClaim *c = &s->claims[claim];
    if (s->only[claim] < 0 || c->n == LLONG_MIN || c->n == LLONG_MAX) return;
    if (c->op == IRON_TOK_EQUALS && c->value) bounds(s, s->of[claim], c->n, c->n, c->turns);
    else if (c->op == IRON_TOK_LESS) c->value ? bounds(s, s->of[claim], LLONG_MIN, c->n - 1, c->turns) : bounds(s, s->of[claim], c->n, LLONG_MAX, c->turns);
    else if (c->op == IRON_TOK_GREATER) c->value ? bounds(s, s->of[claim], c->n + 1, LLONG_MAX, c->turns) : bounds(s, s->of[claim], LLONG_MIN, c->n, c->turns);
}

/* ── The search ──────────────────────────────────────────────────────────── */

static bool fits_now(Search *s, int place) {
    for (int c = 0; c < s->count; c++) {
        if (s->last[c] != place || s->only[c] == place) continue;   /* (what is about one alone was looked at before) */
        --*s->left;
        if (!right(s, c)) return false;
    }
    return true;
}

static bool search(Search *s, int place) {
    if (place == s->place_count) return true;
    for (ptrdiff_t i = 0; i < arrlen(s->places[place].tried) && *s->left > 0; i++) {
        s->places[place].now = s->places[place].tried[i];
        --*s->left;
        if (fits_now(s, place) && search(s, place + 1)) return true;
    }
    return false;
}

static void try_it(Search *s, int place, Value v, const struct Iron_Type *type) {
    Tried *p = &s->places[place];
    if (v.n < p->low || v.n > p->high || arrlen(p->tried) >= TRIED_MAX || (type && !iron_turn_fits(type, v.n))) return;
    p->now = v;
    for (int c = 0; c < s->count; c++) {
        if (s->only[c] != place) continue;
        --*s->left;
        if (!right(s, c)) return;
    }
    arrput(p->tried, v);
}

static void try_value(Search *s, int place, long long n, const struct Iron_Type *type) { try_it(s, place, (Value){ .n = n }, type); }

static void try_text(Search *s, int place, const char *text) {
    if (text && strlen(text) <= TEXT_MAX) try_it(s, place, of_text(text), NULL);
}

/* A string of which more is asked than which one it is: the ones that the program names, two of
 * them after each other, all of them, numbers, and some of each length. */
static void texts_for(Search *s, int place) {
    char text[2 * TEXT_MAX + 8];
    size_t all = 0;
    for (int i = 0; i < s->node_count; i++) {
        const char *one = s->nodes[i].t.kind == IRON_TERM_CONSTANT && is_text(&s->nodes[i]) ? s->nodes[i].t.path : NULL;
        if (!one || strlen(one) > TEXT_MAX) continue;
        try_text(s, place, one);
        for (int k = 0; k < s->node_count; k++) {
            const char *other = s->nodes[k].t.kind == IRON_TERM_CONSTANT && is_text(&s->nodes[k]) ? s->nodes[k].t.path : NULL;
            if (!other || strlen(other) > TEXT_MAX) continue;
            snprintf(text, sizeof(text), "%s%s", one, other);
            try_text(s, place, iron_arena_strdup(s->arena, text, strlen(text)));
        }
    }
    for (int i = 0; i < s->node_count; i++) {
        const char *one = s->nodes[i].t.kind == IRON_TERM_CONSTANT && is_text(&s->nodes[i]) ? s->nodes[i].t.path : NULL;
        if (one && all + strlen(one) < TEXT_MAX) memcpy(text + all, one, strlen(one)), all += strlen(one);
    }
    try_text(s, place, iron_arena_strdup(s->arena, text, all));
    for (int i = 0; i < s->node_count + s->count; i++) {
        const Node *of = i < s->node_count ? &s->nodes[i] : NULL;
        if (of && (of->t.kind != IRON_TERM_CONSTANT || of->t.type)) continue;
        const long long n = of ? of->t.n : s->claims[i - s->node_count].n;
        for (int by = -1; by <= 1 && n > LLONG_MIN && n < LLONG_MAX; by++) {
            snprintf(text, sizeof(text), "%lld", n + by);
            try_text(s, place, iron_arena_strdup(s->arena, text, strlen(text)));
        }
    }
    for (int length = 0; length < 64; length += length < 24 ? 1 : 8) {
        memset(text, '5', (size_t)length);
        try_text(s, place, iron_arena_strdup(s->arena, text, (size_t)length));
        memset(text, 'x', (size_t)length);
        try_text(s, place, iron_arena_strdup(s->arena, text, (size_t)length));
    }
}

static void try_real(Search *s, int place, double is, bool small) {
    if (small) is = (double)(float)is;
    if (isfinite(is)) try_value(s, place, iron_turn_number_of(is), NULL);
}

/* A `Float`: the numbers that the program names, what is around them and between two of them. */
static void reals_for(Search *s, int place, bool small) {
    static const double some[] = { 0, 1, -1, 0.5, 0.25, 0.75, 0.01, 0.99, 2, 3, 5, 10, -10, 100, 1e6, -1e6 };
    const Tried *p = &s->places[place];
    double named[24];
    int count = 0;
    if (p->low != LLONG_MIN) named[count++] = iron_turn_real_at(p->low);
    if (p->high != LLONG_MAX) named[count++] = iron_turn_real_at(p->high);
    for (int i = 0; i < s->node_count && count < 24; i++)
        if (s->nodes[i].t.kind == IRON_TERM_CONSTANT && !is_text(&s->nodes[i])) named[count++] = is_real(&s->nodes[i]) ? iron_turn_real_at(s->nodes[i].t.n) : (double)s->nodes[i].t.n;
    for (int i = 0; i < count; i++) {
        const double at[] = { named[i], nextafter(named[i], HUGE_VAL), nextafter(named[i], -HUGE_VAL), named[i] + 0.5, named[i] - 0.5, named[i] + 1, named[i] - 1, named[i] * 2, named[i] / 2 };
        for (size_t k = 0; k < sizeof(at) / sizeof(*at); k++) try_real(s, place, at[k], small);
        for (int k = 0; k < i; k++) {
            try_real(s, place, (named[i] + named[k]) / 2, small);
            if (named[k] != 0) try_real(s, place, named[i] / named[k], small);
        }
    }
    for (size_t i = 0; i < sizeof(some) / sizeof(*some); i++) try_real(s, place, some[i], small);
}

static void values_for(Search *s, int place) {
    Tried *p = &s->places[place];
    const struct Iron_Type *type = NULL;
    const char *text = NULL;   /* (where it is known which string it is) */
    bool small = false, called = false;
    for (int i = 0; i < s->node_count; i++) {
        const Node *n = &s->nodes[i];
        if (n->place == place && (p->kind == IRON_TERM_NUMBER || p->kind == IRON_TERM_LENGTH)) type = n->t.type;
        if (n->place == place) small = is_small(n);
        called |= s->calls && n->place == place && is_text(n);
    }
    for (int i = 0; i < s->pinned_count; i++)
        if (s->pinned[i].key == p->key && !s->pinned[i].as) text = s->pinned[i].text;
    long long wide;
    if (p->low > p->high) {
        p->whole = true;
        return;
    }
    if (p->kind == IRON_TERM_REAL) {
        if (p->low == p->high) {
            p->whole = true;
            try_value(s, place, p->low, NULL);
        } else reals_for(s, place, small);
        return;
    }
    if (p->kind == IRON_TERM_WORD && called && p->low != p->high) {
        texts_for(s, place);
        return;
    }
    if (p->kind == IRON_TERM_WORD) {
        /* Each that is asked about, and one that is none of these. */
        long long other = 1;
        p->whole = true;
        if (p->low == p->high) {
            try_it(s, place, (Value){ .n = p->low, .text = text }, NULL);
            return;
        }
        for (int c = 0; c < s->count; c++) try_value(s, place, s->claims[c].n, NULL);
        for (int i = 0; i < s->node_count; i++)
            if (s->nodes[i].t.kind == IRON_TERM_CONSTANT) try_value(s, place, s->nodes[i].t.n, NULL);
        for (bool taken = true; taken;) {
            taken = false;
            for (int c = 0; c < s->count; c++) taken |= s->claims[c].n == other;
            for (int i = 0; i < s->node_count; i++) taken |= s->nodes[i].t.kind == IRON_TERM_CONSTANT && s->nodes[i].t.n == other;
            other += taken;
        }
        for (int i = 0; i < s->place_count; i++) try_value(s, place, other + i, NULL);
        return;
    }
    if (p->low != LLONG_MIN && p->high != LLONG_MAX && !__builtin_sub_overflow(p->high, p->low, &wide) && wide < WHOLE_MAX) {
        p->whole = true;
        for (long long n = p->low; n <= p->high; n++) try_value(s, place, n, type);
        return;
    }
    for (long long n = TRIED_FROM; n <= TRIED_TO; n++) try_value(s, place, n, type);
    /* And around what is asked for that is further away. */
    const long long ends[2] = { p->low, p->high };
    for (int i = 0; i < 2 + s->node_count + s->count; i++) {
        const long long at = i < 2 ? ends[i] : i < 2 + s->node_count ? s->nodes[i - 2].t.n : s->claims[i - 2 - s->node_count].n;
        if (at == LLONG_MIN || at == LLONG_MAX || (i >= 2 && i < 2 + s->node_count && s->nodes[i - 2].t.kind != IRON_TERM_CONSTANT)) continue;
        for (int by = -2; by <= 2; by++) {
            long long n;
            if (!__builtin_add_overflow(at, by, &n) && (n < TRIED_FROM || n > TRIED_TO)) try_value(s, place, n, type);
        }
    }
}

static Iron_ClaimsMeet meet(const Iron_TurnTermOf *terms, const Iron_TurnClaim *claims, int count,
                            const Iron_TurnPinned *pinned, int pinned_count, long long *left, bool loose) {
    if (count > CLAIMS_MAX || *left <= 0) return IRON_CLAIMS_NOT_TOLD;
    Search s;
    memset(&s, 0, sizeof(s));
    s.claims = claims;
    s.count = count;
    s.left = left;
    s.loose = loose;
    s.pinned = pinned;
    s.pinned_count = pinned_count;
    for (int i = 0; i < count; i++) {
        s.of[i] = node_of(&s, (Iron_TurnTermOf *)terms, claims[i].of);
        if (s.of[i] < 0) return IRON_CLAIMS_NOT_TOLD;
    }
    Iron_Arena texts;
    if (s.calls) texts = iron_arena_create(4096), s.arena = &texts;
    for (int i = 0; i < count; i++) {
        const unsigned of = about(&s, s.of[i]);
        s.last[i] = s.only[i] = -1;
        for (int k = 0; k < s.place_count; k++)
            if (of & (1u << k)) s.last[i] = k;
        if (of && !(of & (of - 1))) s.only[i] = s.last[i];
        if (!of && !right(&s, i)) {
            if (s.calls) iron_arena_free(&texts);
            return s.unsure ? IRON_CLAIMS_NOT_TOLD : IRON_CLAIMS_NEVER;
        }
    }
    for (int k = 0; k < s.place_count; k++)
        for (int i = 0; i < pinned_count; i++)
            if (pinned[i].key == s.places[k].key && !pinned[i].as) s.places[k].low = s.places[k].high = pinned[i].n;
    /* (First what is said of a place itself, which tells how far a sum may go.) */
    for (int sums = 0; sums < 2; sums++)
        for (int i = 0; i < count; i++)
            if (s.only[i] >= 0 && s.places[s.only[i]].kind != IRON_TERM_WORD && (s.nodes[s.of[i]].place < 0) == sums) bounds_of(&s, i);
    bool whole = true, none = false;
    for (int k = 0; k < s.place_count; k++) {
        values_for(&s, k);
        whole &= s.places[k].whole;
        none |= s.places[k].whole && arrlen(s.places[k].tried) == 0;
    }
    const bool found = !none && search(&s, 0);
    for (int k = 0; k < s.place_count; k++) arrfree(s.places[k].tried);
    if (s.calls) iron_arena_free(&texts);
    return found ? IRON_CLAIMS_MEET : !s.unsure && (none || (whole && *left > 0)) ? IRON_CLAIMS_NEVER : IRON_CLAIMS_NOT_TOLD;
}

Iron_ClaimsMeet iron_turn_claims_meet(const Iron_TurnTermOf *terms, const Iron_TurnClaim *claims, int count,
                                      const Iron_TurnPinned *pinned, int pinned_count, long long *left) {
    const Iron_ClaimsMeet is = meet(terms, claims, count, pinned, pinned_count, left, false);
    if (is != IRON_CLAIMS_NOT_TOLD) return is;
    /* What nothing makes right where `x % 3` may be anything is never right. */
    return meet(terms, claims, count, pinned, pinned_count, left, true) == IRON_CLAIMS_NEVER ? IRON_CLAIMS_NEVER : is;
}
