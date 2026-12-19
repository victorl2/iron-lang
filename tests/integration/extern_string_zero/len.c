/* len.c: a C function that reads its text as C does, up to the first zero
 * byte (tests/integration/extern_string_zero.py). */
#include <stdint.h>

int64_t cLen(const char *s) {
    int64_t n = 0;
    while (s[n]) n++;
    return n;
}

int64_t cLenBoth(const char *a, int64_t between, const char *b) {
    return cLen(a) * 100 + cLen(b) + between * 0;
}
