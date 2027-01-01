/* borrow_turn_answers.c: may all that two turns assumed be so at once? See
 * borrow_turn_answers.h, and "Two answers about one number" in
 * docs/dev/BORROW-CHECK.md. */
#include "analyzer/borrow_turn_answers.h"
#include "analyzer/borrow_turn_numbers.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <limits.h>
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
    TRIED_MAX = 512
};

static const long long LENGTH_MAX = 1ll << 48;   /* of a list, in memory */

static bool is_place(Iron_TermKind k) { return k == IRON_TERM_NUMBER || k == IRON_TERM_LENGTH || k == IRON_TERM_FLAG || k == IRON_TERM_WORD; }

static bool places_in(const Iron_TurnTermOf *terms, uint64_t of, uint64_t **places, int depth) {
    Iron_TurnTermOf *all = (Iron_TurnTermOf *)terms;   /* (a look-up keeps its result there) */
    const ptrdiff_t at = of && depth <= DEPTH_MAX ? hmgeti(all, of) : -1;
    if (at < 0) return false;
    const Iron_TurnTerm t = all[at].value;
    if (t.kind == IRON_TERM_CONSTANT) return true;
    if (t.kind == IRON_TERM_SUM) return places_in(terms, t.a, places, depth + 1) && places_in(terms, t.b, places, depth + 1);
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
    if (t.kind != IRON_TERM_SUM) return true;
    return (t.op == IRON_TOK_PERCENT && t.a == place) || (iron_turn_term_only_rest(terms, t.a, place) && iron_turn_term_only_rest(terms, t.b, place));
}

/* ── What is tried ───────────────────────────────────────────────────────── */

typedef struct { uint64_t key; Iron_TurnTerm t; int a, b, place; } Node;   /* `place`: which one it is, -1 */

typedef struct {
    uint64_t  key;
    Iron_TermKind kind;
    long long low, high;   /* what the claims leave of it */
    long long *tried;      /* stb_ds */
    bool      whole;       /* these are all that it could be */
    long long now;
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
    Node n = { .key = key, .t = terms[at].value, .a = -1, .b = -1, .place = -1 };
    for (int i = 0; i < s->pinned_count && is_place(n.t.kind) && n.t.kind != IRON_TERM_WORD; i++)
        if (s->pinned[i].key == key && !s->pinned[i].as) n.t = (Iron_TurnTerm){ .kind = IRON_TERM_CONSTANT, .n = s->pinned[i].n };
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
    } else if (is_place(n.t.kind)) {
        const bool flag = n.t.kind == IRON_TERM_FLAG;
        n.place = place_add(s, key, n.t.kind, flag || n.t.kind == IRON_TERM_LENGTH ? 0 : LLONG_MIN, flag ? 1 : n.t.kind == IRON_TERM_LENGTH && !(n.t.part == IRON_PART_ANY && n.t.type) ? LENGTH_MAX : LLONG_MAX);   /* (a clock may say more) */
        if (n.place < 0) return -1;
    }
    if (s->node_count == NODES_MAX) return -1;
    s->nodes[s->node_count] = n;
    return s->node_count++;
}

/* The places of the node, a bit for each. */
static unsigned about(const Search *s, int node) {
    const Node *n = &s->nodes[node];
    if (n->place >= 0) return 1u << n->place;
    return n->a < 0 ? 0 : about(s, n->a) | about(s, n->b);
}

static bool value_of(const Search *s, int node, long long *n) {
    const Node *at = &s->nodes[node];
    if (at->place >= 0) *n = s->places[at->place].now;
    else if (at->a < 0) *n = at->t.n;
    else {
        long long x, y;
        if (!value_of(s, at->a, &x) || !value_of(s, at->b, &y)) return false;
        if (at->t.op == IRON_TOK_EQUALS) *n = x == y;
        else if (at->t.op == IRON_TOK_LESS) *n = x < y;
        else return iron_turn_calculated(at->t.op, x, y, at->t.type, n);
    }
    return true;
}

/* Is the claim right for what the places have now? A sum that cannot be
 * calculated, `n / 0`, ends the program. */
static bool right(const Search *s, int claim) {
    const Iron_TurnClaim *c = &s->claims[claim];
    long long n;
    if (!value_of(s, s->of[claim], &n)) return false;
    const bool is = c->op == IRON_TOK_EQUALS ? n == c->n : c->op == IRON_TOK_LESS ? n < c->n : c->op == IRON_TOK_GREATER ? n > c->n : n != 0;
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
    if (n->a < 0 || (low == LLONG_MIN && high == LLONG_MAX) || !n->t.type || !iron_turn_fits(n->t.type, LLONG_MIN)) return;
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

static void try_value(Search *s, int place, long long n, const struct Iron_Type *type) {
    Tried *p = &s->places[place];
    if (n < p->low || n > p->high || arrlen(p->tried) >= TRIED_MAX || (type && !iron_turn_fits(type, n))) return;
    p->now = n;
    for (int c = 0; c < s->count; c++) {
        if (s->only[c] != place) continue;
        --*s->left;
        if (!right(s, c)) return;
    }
    arrput(p->tried, n);
}

static void values_for(Search *s, int place) {
    Tried *p = &s->places[place];
    const struct Iron_Type *type = NULL;
    for (int i = 0; i < s->node_count; i++)
        if (s->nodes[i].place == place && p->kind == IRON_TERM_NUMBER) type = s->nodes[i].t.type;
    long long wide;
    if (p->low > p->high) {
        p->whole = true;
        return;
    }
    if (p->kind == IRON_TERM_WORD) {
        /* Each that is asked about, and one that is none of these. */
        long long other = 1;
        p->whole = true;
        if (p->low == p->high) {
            try_value(s, place, p->low, NULL);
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
    for (int i = 0; i < count; i++) {
        const unsigned of = about(&s, s.of[i]);
        s.last[i] = s.only[i] = -1;
        for (int k = 0; k < s.place_count; k++)
            if (of & (1u << k)) s.last[i] = k;
        if (of && !(of & (of - 1))) s.only[i] = s.last[i];
        if (!of && !right(&s, i)) return IRON_CLAIMS_NEVER;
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
    return found ? IRON_CLAIMS_MEET : none || (whole && *left > 0) ? IRON_CLAIMS_NEVER : IRON_CLAIMS_NOT_TOLD;
}

Iron_ClaimsMeet iron_turn_claims_meet(const Iron_TurnTermOf *terms, const Iron_TurnClaim *claims, int count,
                                      const Iron_TurnPinned *pinned, int pinned_count, long long *left) {
    const Iron_ClaimsMeet is = meet(terms, claims, count, pinned, pinned_count, left, false);
    if (is != IRON_CLAIMS_NOT_TOLD) return is;
    /* What nothing makes right where `x % 3` may be anything is never right. */
    return meet(terms, claims, count, pinned, pinned_count, left, true) == IRON_CLAIMS_NEVER ? IRON_CLAIMS_NEVER : is;
}
