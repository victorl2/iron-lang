/* borrow_turn_library.c: see borrow_turn_library.h. The functions here say what those of
 * stdlib/iron_math.c and runtime/iron_string.c do. tests/integration/turn_library_matrix.py
 * holds the two against each other. */
#include "analyzer/borrow_turn_library.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const Iron_LibraryValue NOTHING = { .is = IRON_LIBRARY_NOTHING };

static Iron_LibraryValue number(long long n) { return (Iron_LibraryValue){ .is = IRON_LIBRARY_NUMBER, .n = n }; }

/* ── Math ────────────────────────────────────────────────────────────────── */

typedef struct { const char *name; double (*one)(double); double (*two)(double, double); bool rough; } MathFunction;

/* (IEEE 754 says what the first four give, to the last bit; C leaves the rest to the library) */
static const MathFunction FUNCTIONS[] = {
    { "sqrt", sqrt, NULL, false }, { "floor", floor, NULL, false }, { "ceil", ceil, NULL, false }, { "round", round, NULL, false },
    { "sin", sin, NULL, true },    { "cos", cos, NULL, true },      { "tan", tan, NULL, true },    { "asin", asin, NULL, true },
    { "acos", acos, NULL, true },  { "log", log, NULL, true },      { "log2", log2, NULL, true },  { "exp", exp, NULL, true },
    { "pow", NULL, pow, true },    { "atan2", NULL, atan2, true },  { "hypot", NULL, hypot, true },
};

Iron_LibraryValue iron_turn_math(const char *name, const Iron_LibraryValue *args, int argc) {
    bool rough = false;
    for (int i = 0; i < argc; i++) {
        if (args[i].is != IRON_LIBRARY_REAL) return NOTHING;
        rough |= args[i].rough;
    }
    if (argc == 1 && strcmp(name, "sign") == 0 && !(rough && args[0].real == 0)) return number((args[0].real > 0) - (args[0].real < 0));
    for (size_t i = 0; i < sizeof(FUNCTIONS) / sizeof(*FUNCTIONS); i++) {
        const MathFunction *f = &FUNCTIONS[i];
        if (strcmp(name, f->name) != 0 || argc != (f->one ? 1 : 2)) continue;
        /* (next to a whole number, `floor` may give the other one; next to a point where the
         * function is steep, what it gives may be far from this) */
        if (rough) return NOTHING;
        const double is = f->one ? f->one(args[0].real) : f->two(args[0].real, args[1].real);
        return isfinite(is) ? (Iron_LibraryValue){ .is = IRON_LIBRARY_REAL, .real = is, .rough = f->rough } : NOTHING;
    }
    return NOTHING;
}

/* ── Strings ─────────────────────────────────────────────────────────────── */

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

static Iron_LibraryValue text(Iron_Arena *arena, const char *from, size_t length) {
    const char *is = iron_arena_strdup(arena, from, length);
    return is ? (Iron_LibraryValue){ .is = IRON_LIBRARY_TEXT, .text = is } : NOTHING;
}

/* A number with spaces around it and nothing else: 0, and `n`. Else 1: there is nothing, 2: it is
 * too large, 3 and more: the first character that is not of a number. */
static long long parse(const char *of, long long *n) {
    const char *s = of;
    while (is_space(*s)) s++;
    *n = 0;
    if (!*s) return 1;
    const bool negative = *s == '-';
    if (*s == '-' || *s == '+') s++;
    if (*s < '0' || *s > '9') return 3 + (s - of);
    long long value = 0;   /* (as a negative number: there is one more of these) */
    bool large = false;
    for (; *s >= '0' && *s <= '9'; s++) large = large || __builtin_mul_overflow(value, 10, &value) || __builtin_sub_overflow(value, *s - '0', &value);
    while (is_space(*s)) s++;
    if (*s) return 3 + (s - of);
    if (large || (!negative && value == LLONG_MIN)) return 2;
    *n = negative ? value : -value;
    return 0;
}

long long iron_turn_parse_status(const char *of) {
    long long n;
    return parse(of, &n);
}

static long long last_of(const char *of, const char *sub) {
    const size_t length = strlen(of), part = strlen(sub);
    for (size_t i = length + 1; i-- > 0;)
        if (part <= length - i && memcmp(of + i, sub, part) == 0) return (long long)i;
    return -1;
}

/* `s.split(sep)`, and each character for itself where that is empty. */
static Iron_LibraryValue split(const char *of, const char *by, Iron_Arena *arena) {
    const size_t step = strlen(by);
    Iron_LibraryValue list = { .is = IRON_LIBRARY_LIST };
    list.parts = iron_arena_alloc(arena, (strlen(of) + 1) * sizeof(*list.parts), _Alignof(const char *));
    if (!list.parts) return NOTHING;
    for (const char *at = of; step || *at;) {
        const char *to = step ? strstr(at, by) : at + 1;
        const size_t length = to ? (size_t)(to - at) : strlen(at);
        if (!(list.parts[list.count++] = iron_arena_strdup(arena, at, length))) return NOTHING;
        if (!to) break;
        at = to + step;
    }
    return list;
}

Iron_LibraryValue iron_turn_text(const char *name, const char *of, const Iron_LibraryValue *args, int argc, int most, Iron_Arena *arena) {
    const size_t length = strlen(of);
    for (int i = 0; i < argc; i++)
        if (args[i].is != IRON_LIBRARY_NUMBER && args[i].is != IRON_LIBRARY_TEXT) return NOTHING;
#define CALLED(method, count) (argc == (count) && strcmp(name, method) == 0)
    if (argc == 0) {
        if (CALLED("len", 0) || CALLED("byte_len", 0)) return number((long long)length);
        if (CALLED("chars", 0)) return split(of, "", arena);
        if (CALLED("trim", 0)) {
            size_t from = 0, to = length;
            while (from < to && is_space(of[from])) from++;
            while (to > from && is_space(of[to - 1])) to--;
            return text(arena, of + from, to - from);
        }
        long long n;
        if (CALLED("_parse_int", 0)) return (void)parse(of, &n), number(n);
        const bool upper = CALLED("upper", 0);
        if (!upper && !CALLED("lower", 0)) return NOTHING;
        char *is = iron_arena_strdup(arena, of, length);
        for (char *p = is; p && *p; p++) *p = (char)(upper ? (*p >= 'a' && *p <= 'z' ? *p - 32 : *p) : (*p >= 'A' && *p <= 'Z' ? *p + 32 : *p));
        return is ? (Iron_LibraryValue){ .is = IRON_LIBRARY_TEXT, .text = is } : NOTHING;
    }
    const long long n = args[0].n, to = argc > 1 && args[1].is == IRON_LIBRARY_NUMBER ? args[1].n : 0;
    if (args[0].is == IRON_LIBRARY_NUMBER) {
        const bool inside = n >= 0 && n < (long long)length;
        if (CALLED("char_at", 1)) return inside ? text(arena, of + n, 1) : NOTHING;
        if (CALLED("byte_at", 1)) return inside ? number((unsigned char)of[n]) : NOTHING;
        if (CALLED("_substring_from", 1)) return n >= 0 && n <= (long long)length ? text(arena, of + n, length - (size_t)n) : NOTHING;
        if (CALLED("repeat", 1)) {
            if (n < 0 || (length && n > most / (long long)length)) return NOTHING;
            char *is = iron_arena_alloc(arena, length * (size_t)n + 1, 1);
            for (long long i = 0; is && i < n && length; i++) memcpy(is + (size_t)i * length, of, length);
            if (is) is[length * (size_t)n] = '\0';
            return is ? (Iron_LibraryValue){ .is = IRON_LIBRARY_TEXT, .text = is } : NOTHING;
        }
        if (CALLED("to_int_or", 1)) {
            long long is;
            return number(parse(of, &is) == 0 ? is : n);
        }
        if (argc != 2) return NOTHING;
        if (args[1].is == IRON_LIBRARY_NUMBER) {
            if (CALLED("byte_at_or", 2)) return number(inside ? (unsigned char)of[n] : to);
            if (CALLED("substring", 2) || CALLED("byte_slice", 2)) return n >= 0 && to >= n && to <= (long long)length ? text(arena, of + n, (size_t)(to - n)) : NOTHING;
            return NOTHING;
        }
        const bool left = CALLED("pad_left", 2);
        if (!left && !CALLED("pad_right", 2)) return NOTHING;
        if (n <= (long long)length) return text(arena, of, length);
        if (n > most) return NOTHING;
        char *is = iron_arena_alloc(arena, (size_t)n + 1, 1);
        if (!is) return NOTHING;
        memset(is, *args[1].text ? *args[1].text : ' ', (size_t)n);
        memcpy(left ? is + ((size_t)n - length) : is, of, length);
        is[n] = '\0';
        return (Iron_LibraryValue){ .is = IRON_LIBRARY_TEXT, .text = is };
    }
    const char *sub = args[0].text, *at = strstr(of, sub);
    const size_t part = strlen(sub);
    if (CALLED("contains", 1)) return number(at != NULL);
    if (CALLED("starts_with", 1)) return number(strncmp(of, sub, part) == 0);
    if (CALLED("ends_with", 1)) return number(part <= length && memcmp(of + length - part, sub, part) == 0);
    if (CALLED("_index_of", 1)) return number(at ? at - of : -1);
    if (CALLED("_rindex_of", 1)) return number(last_of(of, sub));
    if (CALLED("split", 1)) return split(of, sub, arena);
    long long times = 0;
    for (const char *p = part ? at : NULL; p; p = strstr(p + part, sub)) times++;
    if (CALLED("count", 1)) return number(times);
    if (!CALLED("replace", 2) || args[1].is != IRON_LIBRARY_TEXT) return NOTHING;
    const size_t other = strlen(args[1].text), all = length + (size_t)times * other - (size_t)times * part;
    if (!times) return text(arena, of, length);
    if (all > (size_t)most) return NOTHING;
    char *is = iron_arena_alloc(arena, all + 1, 1), *put = is;
    if (!is) return NOTHING;
    for (const char *from = of;; from = at + part) {
        at = strstr(from, sub);
        const size_t before = at ? (size_t)(at - from) : strlen(from);
        memcpy(put, from, before);
        put += before;
        if (!at) break;
        memcpy(put, args[1].text, other);
        put += other;
    }
    *put = '\0';
    return (Iron_LibraryValue){ .is = IRON_LIBRARY_TEXT, .text = is };
#undef CALLED
}

/* ── Numbers with a point ────────────────────────────────────────────────── */

/* The fewest digits that are read as the same number, as iron_fmt_float has them. Of 0 it is not
 * told whether it is -0. */
bool iron_turn_real_text(double d, bool is_f32, char *buf, size_t size) {
    char digits[40];
    if (!isfinite(d) || d == 0 || size < 32) return false;
    for (int most = 0; most < 17; most++) {
        snprintf(digits, sizeof(digits), "%.*e", most, fabs(d));
        if (is_f32 ? strtof(digits, NULL) == (float)fabs(d) : strtod(digits, NULL) == fabs(d)) break;
    }
    char *power = strchr(digits, 'e');
    if (!power) return false;
    const int e = atoi(power + 1);
    *power = '\0';
    char all[24];
    int n = 0;
    for (const char *p = digits; *p; p++)
        if (*p >= '0' && *p <= '9') all[n++] = *p;
    while (n > 1 && all[n - 1] == '0') n--;
    char *o = buf;
    if (d < 0) *o++ = '-';
    if (e >= 0 && e < 21) {
        for (int i = 0; i <= e || i < n; i++) {
            if (i == e + 1) *o++ = '.';
            *o++ = i < n ? all[i] : '0';
        }
    } else if (e < 0 && e >= -6) {
        *o++ = '0', *o++ = '.';
        for (int i = e + 1; i < 0; i++) *o++ = '0';
        for (int i = 0; i < n; i++) *o++ = all[i];
    } else {
        for (int i = 0; i < n; i++) {
            if (i == 1) *o++ = '.';
            *o++ = all[i];
        }
        snprintf(o, 8, "e%c%d", e < 0 ? '-' : '+', abs(e));
        return true;
    }
    *o = '\0';
    return true;
}

Iron_LibraryValue iron_turn_to_real(const char *of, const Iron_LibraryValue *or_else) {
    const char *s = of;
    while (is_space(*s)) s++;
    const char *from = s;
    if (*s == '-' || *s == '+') s++;
    if (*s == 'i' || *s == 'N') return NOTHING;   /* (`inf` and `NaN` are numbers, which are not followed) */
    int count = 0;
    for (; *s >= '0' && *s <= '9'; s++) count++;
    if (*s == '.')
        for (s++; *s >= '0' && *s <= '9'; s++) count++;
    bool is = count > 0;
    if (is && (*s == 'e' || *s == 'E')) {
        s += s[1] == '-' || s[1] == '+' ? 2 : 1;
        is = *s >= '0' && *s <= '9';
        while (*s >= '0' && *s <= '9') s++;
    }
    while (is_space(*s)) s++;
    const double d = is && !*s ? strtod(from, NULL) : INFINITY;
    return isfinite(d) ? (Iron_LibraryValue){ .is = IRON_LIBRARY_REAL, .real = d } : *or_else;
}
