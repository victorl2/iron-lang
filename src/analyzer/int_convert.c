#include "analyzer/int_convert.h"

#include <stdlib.h>
#include <string.h>

const struct Iron_IntConvertTarget IRON_INT_CONVERT_TARGETS[IRON_INT_CONVERT_TARGET_COUNT] = {
    { "int",    "Int"    }, { "int8",   "Int8"   }, { "int16",  "Int16"  },
    { "int32",  "Int32"  }, { "int64",  "Int64"  },
    { "uint",   "UInt"   }, { "uint8",  "UInt8"  }, { "uint16", "UInt16" },
    { "uint32", "UInt32" }, { "uint64", "UInt64" },
};

int iron_int_convert_method(const char *name, size_t name_len, bool *with_default) {
    if (!name || name_len < 4 || memcmp(name, "to_", 3) != 0) return -1;
    const char *t = name + 3;
    size_t len = name_len - 3;
    bool or_form = len > 3 && memcmp(t + len - 3, "_or", 3) == 0;
    if (or_form) len -= 3;
    for (int i = 0; i < IRON_INT_CONVERT_TARGET_COUNT; i++) {
        const char *n = IRON_INT_CONVERT_TARGETS[i].name;
        if (strlen(n) == len && memcmp(n, t, len) == 0) {
            if (with_default) *with_default = or_form;
            return i;
        }
    }
    return -1;
}

static bool ident_char(char c) {
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

/* One bit per method: target index, twice that plus one for the `_or`
 * form. */
static unsigned method_bit(int target, bool with_default) {
    return 1u << (target * 2 + (with_default ? 1 : 0));
}

/* The methods written in text[0..len): an identifier `to_<type>` or
 * `to_<type>_or` that follows a `.`, with any white space between. */
static unsigned methods_written(const char *text, size_t len) {
    unsigned used = 0;
    const char *p = text;
    const char *end = text + len;
    while (p + 3 < end) {
        const char *t = memchr(p, 't', (size_t)(end - p));
        if (!t || t + 3 >= end) break;
        p = t + 1;
        if (t[1] != 'o' || t[2] != '_') continue;
        if (t > text && ident_char(t[-1])) continue;
        const char *e = t + 3;
        while (e < end && ident_char(*e)) e++;
        bool with_default = false;
        int target = iron_int_convert_method(t, (size_t)(e - t), &with_default);
        p = e;
        if (target < 0) continue;
        const char *b = t;
        while (b > text && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\n' || b[-1] == '\r')) b--;
        if (b > text && b[-1] == '.') used |= method_bit(target, with_default);
    }
    return used;
}

size_t iron_int_convert_prune(char *text, size_t len,
                              const char *const *roots, const size_t *root_lens, int nroots) {
    if (!text) return len;
    /* The tests of the library itself ask for all of it. */
    const char *whole = getenv("IRON_STDLIB_WHOLE");
    if (whole && whole[0] && strcmp(whole, "0") != 0) return len;
    unsigned used = 0;
    for (int i = 0; i < nroots; i++)
        if (roots[i]) used |= methods_written(roots[i], root_lens[i]);

    /* A conversion function starts a line with `func __int_to_<type>(` or
     * `func __uint_to_<type>(` and ends with the first line that starts
     * with `}`. Anything of another shape is kept as it is. The text is
     * rewritten in place, from the start: `out` never passes `line`. */
    static const char *const k_heads[] = { "func __int_", "func __uint_" };
    char *line = text;
    char *end = text + len;
    char *out = text;
    while (line < end) {
        char *eol = memchr(line, '\n', (size_t)(end - line));
        char *next = eol ? eol + 1 : end;
        const char *name = NULL;
        for (int h = 0; h < 2 && !name; h++) {
            size_t hl = strlen(k_heads[h]);
            if ((size_t)(next - line) > hl && memcmp(line, k_heads[h], hl) == 0) name = line + hl;
        }
        bool removed = false;
        if (name) {
            const char *e = name;
            while (e < next && ident_char(*e)) e++;
            bool with_default = false;
            int target = iron_int_convert_method(name, (size_t)(e - name), &with_default);
            if (target >= 0 && e < next && *e == '(' &&
                !(used & method_bit(target, with_default))) {
                /* Find the closing line before removing anything. */
                char *close = next;
                while (close < end && *close != '}') {
                    char *ce = memchr(close, '\n', (size_t)(end - close));
                    close = ce ? ce + 1 : end;
                }
                if (close < end) {
                    char *ce = memchr(close, '\n', (size_t)(end - close));
                    char *stop = ce ? ce + 1 : end;
                    /* Only the line breaks of the function stay. */
                    for (char *c = line; c < stop; c++)
                        if (*c == '\n') *out++ = '\n';
                    next = stop;
                    removed = true;
                }
            }
        }
        if (!removed) {
            size_t n = (size_t)(next - line);
            if (out != line) memmove(out, line, n);
            out += n;
        }
        line = next;
    }
    return (size_t)(out - text);
}
