/* c_units.c: cuts the generated C into units (c_units.h). */
#include "cli/c_units.h"

#include "util/strbuf.h"
#include "vendor/stb_ds.h"

#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* A default build of a program with fewer functions is one file. */
#define MIN_FUNCS 2000
/* A source file with this many functions is a unit of its own. */
#define OWN_UNIT_FUNCS 1000
/* The functions of a group of smaller files, about, and the most groups.
 * Each unit reads the runtime's headers again, which is what more cost. */
#define GROUP_FUNCS 400
#define MAX_GROUPS 64
#define FORCED_GROUPS 4
/* A constant whose text is longer is defined once. */
#define LARGE_CONST 512

IronCUnitsMode iron_c_units_mode(void) {
    const char *env = getenv("IRON_C_UNITS");
    if (env && strcmp(env, "force") == 0) return IRON_C_UNITS_FORCE;
    if (env && strcmp(env, "off") == 0) return IRON_C_UNITS_OFF;
    return IRON_C_UNITS_AUTO;
}

/* ── Names ────────────────────────────────────────────────────────────── */

typedef struct {
    const char *s;
    int len;
    int seen;        /* the last item that refers to it */
    int mark;        /* the last unit that has what it names, + 1 */
    int defs;        /* the items that declare it: into Cut.defs; -1 */
    int members;     /* a family: the items of its names; -1 */
    bool local;      /* a function some declaration gives internal linkage */
    bool inlined;    /* a function that must be inlined */
    int funcs;       /* a source file: its functions */
    int unit;        /* a source file: its unit, or 0 */
    bool helper;     /* a function of a family */
    bool family;     /* the prefix of the names one macro defines */
} Name;

typedef enum {
    ITEM_KEPT,       /* a directive that every unit has */
    ITEM_DECL,       /* a type, macro, prototype or constant: repeated */
    ITEM_FUNC,       /* a function definition */
    ITEM_GLOBAL,     /* a variable or table: defined in unit 0 */
    ITEM_PINNED      /* only in unit 0 */
} ItemKind;

typedef struct {
    const char *s, *e;     /* the text */
    ItemKind kind;
    int name;              /* the function or variable; -1 */
    int family;            /* a macro: the prefix of its names; -1 */
    int refs, ref_count;   /* into Cut.refs */
    const char *file;      /* a function: its source file, in the text */
    int file_len;
    const char *site;      /* the site in effect before it, when it uses it */
    int unit;              /* a function: its unit */
    int mark;              /* the last unit that has it, + 1 */
    bool numbered;         /* has a name that is counted within the unit */
    bool body;             /* a function with its body */
    bool is_static;        /* its declaration says `static` (or `extern`) itself */
    const char *static_at; /* a global: its `static`, or NULL */
    const char *head_end;  /* a global: where its initializer or `;` starts */
} Item;

typedef struct { int item, next; } Def;

typedef struct {
    Name *names;           /* stb_ds arrays */
    Item *items;
    Def *defs;
    int *refs;
    int *slots;            /* the hash table of names: index + 1 */
    size_t slot_count;
    char **owned;          /* names that are not in the text */
    const char *site;      /* the last `#define IRON_SITE` line read */
    bool families;         /* a macro defines names */
    bool text;             /* something that is no directive was read */
    const char *why;
} Cut;

static uint64_t text_hash(const char *s, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 1099511628211ULL;
    return h ^ (h >> 29);
}

static void grow_slots(Cut *c) {
    size_t count = c->slot_count ? c->slot_count * 2 : 4096;
    int *slots = calloc(count, sizeof(*slots));
    if (!slots) abort();
    for (ptrdiff_t i = 0; i < arrlen(c->names); i++) {
        size_t at = text_hash(c->names[i].s, (size_t)c->names[i].len) & (count - 1);
        while (slots[at]) at = (at + 1) & (count - 1);
        slots[at] = (int)i + 1;
    }
    free(c->slots);
    c->slots = slots;
    c->slot_count = count;
}

/* The name's index; -1 when it is new and `add` is false. */
static int name_of(Cut *c, const char *s, size_t len, bool add) {
    if (add && (size_t)arrlen(c->names) * 2 >= c->slot_count) grow_slots(c);
    if (!c->slot_count) return -1;
    size_t at = text_hash(s, len) & (c->slot_count - 1);
    for (; c->slots[at]; at = (at + 1) & (c->slot_count - 1)) {
        const Name *n = &c->names[c->slots[at] - 1];
        if ((size_t)n->len == len && memcmp(n->s, s, len) == 0) return c->slots[at] - 1;
    }
    if (!add) return -1;
    Name n = { .s = s, .len = (int)len, .seen = -1, .defs = -1, .members = -1 };
    arrput(c->names, n);
    c->slots[at] = (int)arrlen(c->names);
    return (int)arrlen(c->names) - 1;
}

/* Puts the item on a list that starts at *head. */
static void link_item(Cut *c, int *head, int item) {
    Def d = { .item = item, .next = *head };
    arrput(c->defs, d);
    *head = (int)arrlen(c->defs) - 1;
}

/* ── Tokens ───────────────────────────────────────────────────────────── */

typedef enum { TOK_END, TOK_NAME, TOK_DIRECTIVE, TOK_LITERAL, TOK_PUNCT } TokKind;

typedef struct {
    const char *p;
    bool line_start;
    TokKind kind;
    const char *s, *e;     /* the token; a directive to the end of its line */
} Lexer;

static bool name_start(char ch) { return isalpha((unsigned char)ch) || ch == '_'; }
static bool name_char(char ch) { return isalnum((unsigned char)ch) || ch == '_'; }

static const char *skip_quoted(const char *p) {
    char q = *p++;
    while (*p && *p != q) p += *p == '\\' && p[1] ? 2 : 1;
    return *p ? p + 1 : p;
}

static const char *line_end(const char *p) {
    while (*p && *p != '\n') p += *p == '\\' && p[1] ? 2 : 1;
    return p;
}

static TokKind next_token(Lexer *lx) {
    const char *p = lx->p;
    for (;;) {
        if (*p == '\n') { lx->line_start = true; p++; }
        else if (*p == ' ' || *p == '\t' || *p == '\r') p++;
        else if (p[0] == '/' && p[1] == '*') {
            const char *end = strstr(p + 2, "*/");
            p = end ? end + 2 : p + strlen(p);
        } else if (p[0] == '/' && p[1] == '/') p = line_end(p);
        else break;
    }
    lx->s = p;
    if (!*p) lx->kind = TOK_END;
    else if (*p == '#' && lx->line_start) { lx->kind = TOK_DIRECTIVE; p = line_end(p); }
    else if (name_start(*p)) { lx->kind = TOK_NAME; while (name_char(*p)) p++; }
    else if (*p == '"' || *p == '\'') { lx->kind = TOK_LITERAL; p = skip_quoted(p); }
    else if (isdigit((unsigned char)*p)) {
        lx->kind = TOK_LITERAL;
        while (name_char(*p) || *p == '.' || ((*p == '+' || *p == '-') && strchr("eEpP", p[-1]))) p++;
    } else { lx->kind = TOK_PUNCT; p++; }
    lx->line_start = false;
    lx->e = lx->p = p;
    return lx->kind;
}

static bool is_word(const Lexer *lx, const char *word) {
    size_t n = strlen(word);
    return lx->kind == TOK_NAME && (size_t)(lx->e - lx->s) == n && memcmp(lx->s, word, n) == 0;
}

static bool starts_with(const char *s, const char *e, const char *word) {
    size_t n = strlen(word);
    return (size_t)(e - s) >= n && memcmp(s, word, n) == 0;
}

/* The number of a lambda, a task, a parallel loop or a literal is a counter
 * of the whole program: `at` is its first digit in the name [s, e), or
 * NULL. */
static const char *counted(const char *s, const char *e) {
    static const char *const k[] = { "__lambda_", "__spawn_", "__pfor_", "_iron_lit_" };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        const char *d = s + strlen(k[i]);
        if (d < e && starts_with(s, e, k[i]) && isdigit((unsigned char)*d)) return d;
    }
    return NULL;
}

/* ── Items ────────────────────────────────────────────────────────────── */

/* The declaration being read. */
typedef struct {
    Item it;
    int index;             /* of the item */
    int depth;             /* of ( [ { */
    int nest;              /* of #if */
    int skip;              /* inside the ( ) of __attribute__ and the like: its depth, or -1 */
    bool skip_next;
    bool started;          /* a declaration is unfinished */
    bool text;             /* it has more than directives */
    bool whole;            /* inside #if: a declaration ended */
    bool defines;          /* it has a function, a variable or a table */
    bool pinned;
    bool is_static, is_extern, is_const, pointer, inlined;
    bool aggregate, is_enum, is_typedef;
    bool local_site;       /* it set IRON_SITE */
    int func;              /* the name before the first ( */
    int last;              /* the last name outside any bracket */
    int tag;               /* after struct, union or enum */
    int pointee;           /* NAME of `(*NAME)` */
    int macro;             /* an IRON_... name that starts it */
    const char *arg;       /* where the macro's argument starts */
    int args;              /* arguments of the macro read */
    int var;               /* the name before the first = or [ or ; */
    char prev, prev2;      /* the last two tokens: 'a' for a name */
} Reading;

static int add_name(Cut *c, Reading *r, const char *s, const char *e) {
    /* The values of a function are its own. */
    if (e - s > 2 && s[0] == '_' && s[1] == 'v' && isdigit((unsigned char)s[2])) return -1;
    int n = name_of(c, s, (size_t)(e - s), true);
    if (c->names[n].seen != r->index) {
        c->names[n].seen = r->index;
        arrput(c->refs, n);
        if (!r->it.numbered && counted(s, e)) r->it.numbered = true;
    }
    return n;
}

static void define(Cut *c, const Reading *r, int name) {
    if (name >= 0) link_item(c, &c->names[name].defs, r->index);
}

/* A directive: its names, and what it says about IRON_SITE. */
static void read_directive(Cut *c, Reading *r, const Lexer *line) {
    char *text = malloc((size_t)(line->e - line->s) + 1);
    if (!text) abort();
    memcpy(text, line->s, (size_t)(line->e - line->s));
    text[line->e - line->s] = '\0';
    Lexer lx = { .p = text + 1 };
    TokKind k = next_token(&lx);
    bool define_line = is_word(&lx, "define");
    if (is_word(&lx, "if") || is_word(&lx, "ifdef") || is_word(&lx, "ifndef")) r->nest++;
    else if (is_word(&lx, "endif")) r->nest--;
    bool names = define_line || r->text;
    bool first = true;
    while (names && k != TOK_END && (k = next_token(&lx)) != TOK_END) {
        if (k != TOK_NAME) { first = false; continue; }
        const char *s = line->s + (lx.s - text), *e = line->s + (lx.e - text);
        if (first && define_line && is_word(&lx, "IRON_SITE")) {
            c->site = line->s;
            r->local_site = true;
            if (!r->it.file && next_token(&lx) == TOK_LITERAL && *lx.s == '"') {
                r->it.file = line->s + (lx.s - text) + 1;
                r->it.file_len = (int)(lx.e - lx.s) - 2;
            }
            break;
        }
        if (first && define_line && is_word(&lx, "IRON_SIMD_LOCAL_FEATURES")) r->pinned = true;
        int n = add_name(c, r, s, e);
        if (first && define_line && r->depth == 0) define(c, r, n);
        first = false;
    }
    free(text);
}

static void begin_declaration(Reading *r) {
    r->started = r->is_static = r->is_extern = r->is_const = r->pointer = false;
    r->inlined = r->aggregate = r->is_enum = r->is_typedef = r->skip_next = false;
    r->skip = r->func = r->last = r->tag = r->pointee = r->macro = r->var = -1;
    r->args = 0;
    r->prev = r->prev2 = 0;
    r->it.body = false;
    r->it.static_at = r->it.head_end = NULL;
}

/* IRON_LIST_DECL and the like: a macro called where a declaration stands. */
static bool macro_name(const char *s, const char *e) {
    if (!starts_with(s, e, "IRON_")) return false;
    for (const char *p = s; p < e; p++)
        if (!isupper((unsigned char)*p) && !isdigit((unsigned char)*p) && *p != '_') return false;
    return true;
}

/* An argument of such a macro ends at `e`: the one the names it defines
 * start with, the first or, of a list, the second. */
static void macro_argument(Cut *c, Reading *r, const char *e) {
    const Name *macro = &c->names[r->macro];
    bool list = false;
    for (int i = 0; i + 6 <= macro->len && !list; i++) list = memcmp(macro->s + i, "_LIST_", 6) == 0;
    /* IRON_HMAP_DEFINE and _TYPE also define the type itself. */
    bool type = !list && !(macro->len > 6 && memcmp(macro->s + macro->len - 6, "_FUNCS", 6) == 0);
    if (r->args++ != (list ? 1 : 0)) return;
    const char *s = r->arg;
    while (s < e && isspace((unsigned char)*s)) s++;
    while (e > s && isspace((unsigned char)e[-1])) e--;
    int n;
    if (list) {
        size_t len = strlen("Iron_List_") + (size_t)(e - s);
        char *made = malloc(len + 1);
        if (!made) abort();
        memcpy(made, "Iron_List_", strlen("Iron_List_"));
        memcpy(made + strlen("Iron_List_"), s, (size_t)(e - s));
        made[len] = '\0';
        arrput(c->owned, made);
        n = name_of(c, made, len, true);
    } else {
        n = name_of(c, s, (size_t)(e - s), true);
    }
    c->names[n].family = c->families = true;
    link_item(c, &c->names[n].members, r->index);
    if (type) define(c, r, n);
    r->it.family = n;
}

/* A name outside the body of a function. */
static void read_name(Cut *c, Reading *r, const Lexer *lx) {
    if (r->skip >= 0) {
        if (is_word(lx, "always_inline")) r->inlined = true;
        if (is_word(lx, "constructor") || is_word(lx, "used") || is_word(lx, "target")) r->pinned = true;
        add_name(c, r, lx->s, lx->e);
        return;
    }
    r->skip_next = false;
    if (r->depth == 0) {
        r->macro = -1;
        if (is_word(lx, "static")) { r->is_static = true; r->it.static_at = lx->s; return; }
        if (is_word(lx, "extern")) { r->is_extern = true; return; }
        if (is_word(lx, "typedef")) { r->is_typedef = true; return; }
        if (is_word(lx, "const")) { r->is_const = true; r->pointer = false; return; }
        if (is_word(lx, "IRON_ARCHIVE_LOCAL")) { r->is_static = true; return; }
        if (is_word(lx, "__attribute__") || is_word(lx, "__typeof__") || is_word(lx, "_Alignas") ||
            is_word(lx, "_Atomic")) { r->skip_next = true; return; }
        if (is_word(lx, "struct") || is_word(lx, "union") || is_word(lx, "enum")) {
            r->aggregate = true;
            r->is_enum = is_word(lx, "enum");
            r->tag = -2;
            return;
        }
    }
    int n = add_name(c, r, lx->s, lx->e);
    if (r->depth == 0) {
        r->last = n;
        if (r->tag == -2) r->tag = n;
    } else {
        if (r->depth == 1 && r->is_enum && (r->prev == '{' || r->prev == ',')) define(c, r, n);
        if (r->depth == 1 && r->pointee == -1 && r->prev == '*' && r->prev2 == '(') r->pointee = n;
    }
}

/* A punctuation mark; true when the declaration ends with it. */
static bool read_punct(Cut *c, Reading *r, const char *at) {
    switch (*at) {
        case '(': case '[': case '{':
            if (r->skip < 0 && r->depth == 0) {
                if (r->skip_next && *at == '(') r->skip = 0;
                else if (*at == '(' && r->macro >= 0) r->arg = at + 1;
                else if (*at == '(' && r->func == -1 && r->var == -1 && r->prev == 'a') r->func = r->last;
                else if (*at == '[' && r->var == -1) r->var = r->last;
                else if (*at == '{') {
                    if (r->prev == ')' && r->func >= 0 && !r->aggregate && r->var == -1) r->it.body = true;
                }
            }
            r->skip_next = false;
            r->depth++;
            return false;
        case ')': case ']': case '}':
            if (--r->depth < 0) { c->why = "a bracket is closed twice"; return true; }
            if (r->depth > 0) return false;
            if (r->skip == 0) { r->skip = -1; return false; }
            if (*at == ')' && r->macro >= 0) { macro_argument(c, r, at); return true; }
            return *at == '}' && r->it.body;
        case ',':
            if (r->macro >= 0 && r->depth == 1) { macro_argument(c, r, at); r->arg = at + 1; }
            return false;
        case '*':
            if (r->depth == 0) r->pointer = true;
            return false;
        case '=': case ';':
            if (r->depth > 0) return false;
            if (r->var == -1) r->var = r->last;
            if (!r->it.head_end) r->it.head_end = at;
            return *at == ';';
        default:
            return false;
    }
}

/* What the declaration that just ended is, and the names it declares. */
static void end_declaration(Cut *c, Reading *r) {
    Item *it = &r->it;
    if (r->macro >= 0) {
        it->kind = ITEM_DECL;
        return;
    }
    if (r->aggregate || r->is_typedef) {
        it->kind = ITEM_DECL;
        if (r->tag >= 0) define(c, r, r->tag);
        if (r->is_typedef) define(c, r, r->pointee >= 0 ? r->pointee : r->last);
        return;
    }
    bool function = r->func >= 0 && r->pointee == -1;
    int name = function ? r->func : r->pointee >= 0 ? r->pointee : r->var;
    if (name < 0) { c->why = "a declaration without a name"; return; }
    define(c, r, name);
    Name *n = &c->names[name];
    it->name = name;
    it->is_static = r->is_static || r->is_extern;
    if (function) {
        n->local |= r->is_static;
        n->inlined |= r->inlined;
        r->defines |= it->body;
        it->kind = it->body ? ITEM_FUNC : ITEM_DECL;
        if (it->body && n->len == 4 && memcmp(n->s, "main", 4) == 0) r->pinned = true;
        return;
    }
    r->defines |= !r->is_extern;
    if (r->is_extern || counted(n->s, n->s + n->len)) { it->kind = ITEM_DECL; return; }
    /* A constant is written nowhere, so a copy in each unit is as good. A
     * pointer to a constant is a variable. */
    bool constant = r->is_const && !r->pointer && *it->head_end == '=';
    it->kind = constant && it->e - it->s <= LARGE_CONST ? ITEM_DECL : ITEM_GLOBAL;
}

/* Reads the next item into c->items. False at the end of the text, and with
 * c->why when the text is not understood. */
static bool read_item(Cut *c, Lexer *lx) {
    Reading r;
    memset(&r, 0, sizeof(r));
    r.index = (int)arrlen(c->items);
    r.it.name = r.it.family = r.it.unit = -1;
    r.it.refs = (int)arrlen(c->refs);
    begin_declaration(&r);
    const char *site_before = c->site;
    for (bool more = true; more && !c->why;) {
        TokKind k = next_token(lx);
        if (k == TOK_END) {
            if (r.it.s) c->why = "the text ends inside a declaration";
            return false;
        }
        if (!r.it.s && k == TOK_DIRECTIVE && c->text && starts_with(lx->s, lx->e, "#undef")) {
            /* What the item before defined for itself. */
            c->items[r.index - 1].e = lx->e;
            continue;
        }
        if (!r.it.s && k == TOK_PUNCT && *lx->s == ';') continue;
        if (!r.it.s) r.it.s = lx->s;
        r.it.e = lx->e;
        if (k == TOK_DIRECTIVE) {
            read_directive(c, &r, lx);
            if (r.nest < 0) c->why = "an #endif without its #if";
            more = r.nest > 0 || r.started;
            continue;
        }
        r.text = c->text = true;
        bool first = !r.started;
        r.started = true;
        bool ends = false;
        if (k == TOK_NAME) {
            if (!r.local_site && is_word(lx, "IRON_SITE")) r.it.site = site_before;
            if (r.it.body) add_name(c, &r, lx->s, lx->e);
            else read_name(c, &r, lx);
            if (first && macro_name(lx->s, lx->e)) r.macro = name_of(c, lx->s, (size_t)(lx->e - lx->s), true);
        } else if (k == TOK_PUNCT) {
            ends = read_punct(c, &r, lx->s);
        }
        r.prev2 = r.prev;
        r.prev = k == TOK_NAME ? 'a' : k == TOK_PUNCT ? *lx->s : '0';
        if (!ends || c->why) continue;
        end_declaration(c, &r);
        if (r.nest > 0) {
            r.whole = true;
            begin_declaration(&r);
            r.it.kind = ITEM_DECL;
        } else {
            more = false;
        }
    }
    if (c->why) return false;
    if (!r.text) r.it.kind = c->text && r.pinned ? ITEM_PINNED : r.nest == 0 && c->text &&
                             starts_with(r.it.s, r.it.e, "#define") ? ITEM_DECL : ITEM_KEPT;
    else if (r.pinned || (r.whole && r.defines)) r.it.kind = ITEM_PINNED;
    else if (r.whole) r.it.kind = ITEM_DECL;   /* types and prototypes */
    r.it.ref_count = (int)arrlen(c->refs) - r.it.refs;
    arrput(c->items, r.it);
    return !c->why;
}

/* ── Units ────────────────────────────────────────────────────────────── */

/* Puts the items of each name that starts with a family's prefix on the
 * family's list: IRON_HMAP_DEFINE(M, ..) calls M_khash. The functions among
 * them are helpers as those of the macro are, whatever they are declared
 * as. */
static void collect_families(Cut *c) {
    if (!c->families) return;
    for (ptrdiff_t i = 0; i < arrlen(c->names); i++) {
        if (c->names[i].defs < 0) continue;
        for (int len = 1; len < c->names[i].len; len++) {
            if (c->names[i].s[len] != '_') continue;
            int f = name_of(c, c->names[i].s, (size_t)len, false);
            if (f < 0 || !c->names[f].family) continue;
            for (int d = c->names[i].defs; d >= 0; d = c->defs[d].next) {
                link_item(c, &c->names[f].members, c->defs[d].item);
                if (c->items[c->defs[d].item].name == (int)i && c->items[c->defs[d].item].kind != ITEM_GLOBAL)
                    c->names[i].helper = true;
            }
        }
    }
}

/* Gives each function its unit; returns the number of units. */
static int assign_units(Cut *c, bool force) {
    int funcs = 0, grouped = 0, units = 1;
    for (ptrdiff_t i = 0; i < arrlen(c->items); i++) {
        Item *it = &c->items[i];
        if (it->kind == ITEM_PINNED && it->name >= 0) c->names[it->name].inlined = false;
        if (it->kind != ITEM_FUNC) continue;
        if (c->names[it->name].local || c->names[it->name].helper) { it->kind = ITEM_DECL; continue; }
        funcs++;
        if (it->file && !force) {
            int file = name_of(c, it->file, (size_t)it->file_len, true);   /* can move c->names */
            c->names[file].funcs++;
        }
    }
    if (funcs < (force ? 1 : MIN_FUNCS)) return 1;
    for (ptrdiff_t i = 0; i < arrlen(c->names); i++) {
        if (c->names[i].funcs >= OWN_UNIT_FUNCS) c->names[i].unit = units++;
        else grouped += c->names[i].funcs;
    }
    int groups = 1;
    while (groups < MAX_GROUPS && groups * GROUP_FUNCS < grouped) groups *= 2;
    if (force) groups = FORCED_GROUPS;
    for (ptrdiff_t i = 0; i < arrlen(c->items); i++) {
        Item *it = &c->items[i];
        if (it->kind != ITEM_FUNC) continue;
        int by = it->file && !force ? name_of(c, it->file, (size_t)it->file_len, true) : it->name;
        const Name *key = &c->names[by];
        it->unit = key->unit ? key->unit
                             : units + (int)(text_hash(key->s, (size_t)key->len) % (uint64_t)groups);
    }
    return units + groups;
}

/* Whether unit `u` has the item when it reaches it. */
static bool belongs(const Cut *c, const Item *it, int u) {
    if (it->kind == ITEM_PINNED) return u == 0;
    return it->kind != ITEM_FUNC || it->unit == u || c->names[it->name].inlined;
}

static void reach_items(Cut *c, int list, int u, int **stack) {
    for (int d = list; d >= 0; d = c->defs[d].next) {
        Item *it = &c->items[c->defs[d].item];
        if (it->mark == u + 1 || !belongs(c, it, u)) continue;
        it->mark = u + 1;
        arrput(*stack, c->defs[d].item);
    }
}

static void reach_name(Cut *c, int name, int u, int **stack) {
    Name *n = &c->names[name];
    if (n->mark == u + 1) return;
    n->mark = u + 1;
    reach_items(c, n->defs, u, stack);
    if (!c->families) return;
    for (int len = 1; len < n->len; len++) {
        if (n->s[len] != '_') continue;
        int f = name_of(c, n->s, (size_t)len, false);
        if (f >= 0 && c->names[f].family) reach_items(c, c->names[f].members, u, stack);
    }
}

/* Marks what unit `u` has; false when it has no function of its own. */
static bool reach(Cut *c, int u) {
    int *stack = NULL;
    for (ptrdiff_t i = 0; i < arrlen(c->items); i++) {
        Item *it = &c->items[i];
        if (it->kind == ITEM_FUNC ? it->unit != u
                                  : u != 0 || (it->kind != ITEM_PINNED && it->kind != ITEM_GLOBAL)) continue;
        it->mark = u + 1;
        arrput(stack, (int)i);
    }
    bool any = arrlen(stack) > 0;
    while (arrlen(stack) > 0) {
        const Item *it = &c->items[arrpop(stack)];
        if (it->family >= 0) reach_items(c, c->names[it->family].members, u, &stack);
        for (int k = 0; k < it->ref_count; k++) reach_name(c, c->refs[it->refs + k], u, &stack);
    }
    arrfree(stack);
    return any;
}

/* ── The text of a unit ───────────────────────────────────────────────── */

typedef struct { int key, value; } Renumbered;   /* stb_ds map */

typedef struct {
    Iron_StrBuf sb;
    Renumbered *numbers[4];   /* by kind of counter: its number in this unit */
    int counts[4];
} Unit;

/* Copies text, with the counted names numbered as they come in this unit. */
static void put_numbered(Unit *un, const char *s, const char *e) {
    const char *from = s;
    for (const char *p = s; p < e;) {
        if (*p == '"' || *p == '\'') { p = skip_quoted(p); continue; }
        if (isdigit((unsigned char)*p)) { while (p < e && name_char(*p)) p++; continue; }
        if (!name_start(*p)) { p++; continue; }
        const char *end = p;
        while (end < e && name_char(*end)) end++;
        const char *digits = counted(p, end);
        if (digits) {
            int kind = p[1] == 'i' ? 0 : p[2] == 'l' ? 1 : p[2] == 's' ? 2 : 3;
            int number = atoi(digits);
            ptrdiff_t at = hmgeti(un->numbers[kind], number);
            int mine = at >= 0 ? un->numbers[kind][at].value : un->counts[kind]++;
            if (at < 0) hmput(un->numbers[kind], number, mine);
            iron_strbuf_append(&un->sb, from, (size_t)(digits - from));
            iron_strbuf_appendf(&un->sb, "%d", mine);
            while (digits < end && isdigit((unsigned char)*digits)) digits++;
            from = digits;
        }
        p = end;
    }
    iron_strbuf_append(&un->sb, from, (size_t)(e - from));
}

static void put_text(Unit *un, const Item *it, const char *s, const char *e) {
    if (it->numbered) put_numbered(un, s, e);
    else iron_strbuf_append(&un->sb, s, (size_t)(e - s));
}

static void put_item(Cut *c, Unit *un, const Item *it, int u) {
    if (it->name >= 0 && it->kind != ITEM_GLOBAL && !it->is_static) {
        /* A function that must be inlined is defined in its unit; the
         * others have a copy of their own. */
        const Name *n = &c->names[it->name];
        int home = -1;
        for (int d = n->defs; n->inlined && d >= 0 && home < 0; d = c->defs[d].next)
            home = c->items[c->defs[d].item].unit;
        if (n->helper || (home >= 0 && home != u)) iron_strbuf_appendf(&un->sb, "static __attribute__((unused)) ");
    }
    if (it->site)
        iron_strbuf_appendf(&un->sb, "#undef IRON_SITE\n%.*s\n", (int)(line_end(it->site) - it->site), it->site);
    if (it->kind != ITEM_GLOBAL) {
        put_text(un, it, it->s, it->e);
    } else {
        iron_strbuf_appendf(&un->sb, "%s__attribute__((visibility(\"hidden\"))) ", u ? "extern " : "");
        const char *from = it->s, *end = u ? it->head_end : it->e;
        if (it->static_at) {
            put_text(un, it, from, it->static_at);
            from = it->static_at + strlen("static");
        }
        put_text(un, it, from, end);
        if (u) iron_strbuf_append_char(&un->sb, ';');
    }
    iron_strbuf_append_char(&un->sb, '\n');
}

static char *unit_text(Cut *c, int u) {
    Unit un;
    memset(&un, 0, sizeof(un));
    un.sb = iron_strbuf_create(65536);
    iron_strbuf_appendf(&un.sb, "#define IRON_BUILDING_ARCHIVE\n");
    for (ptrdiff_t i = 0; i < arrlen(c->items); i++)
        if (c->items[i].kind == ITEM_KEPT || c->items[i].mark == u + 1) put_item(c, &un, &c->items[i], u);
    char *text = malloc(un.sb.len + 1);
    if (!text) abort();
    memcpy(text, iron_strbuf_get(&un.sb), un.sb.len + 1);
    iron_strbuf_free(&un.sb);
    for (int k = 0; k < 4; k++) hmfree(un.numbers[k]);
    return text;
}

char **iron_c_units_cut(const char *text, bool force, int *n, const char **why) {
    Cut c;
    memset(&c, 0, sizeof(c));
    Lexer lx = { .p = text, .line_start = true };
    char **out = NULL;
    *n = 0;
    while (read_item(&c, &lx)) {}
    int units = 1;
    if (!c.why) {
        collect_families(&c);
        units = assign_units(&c, force);
    }
    if (!c.why && units > 1) {
        out = calloc((size_t)units, sizeof(*out));
        if (!out) abort();
        for (int u = 0; u < units; u++)
            if (reach(&c, u)) out[(*n)++] = unit_text(&c, u);
    }
    *why = c.why;
    for (ptrdiff_t i = 0; i < arrlen(c.owned); i++) free(c.owned[i]);
    arrfree(c.owned);
    arrfree(c.names);
    arrfree(c.items);
    arrfree(c.defs);
    arrfree(c.refs);
    free(c.slots);
    return out;
}
