#include <stdio.h>
#include <string.h>
#include <time.h>

// Scalar MySQL backslash escaping, including embedded NULs.
static size_t escape(char *out, const char *src, size_t len) {
    size_t used = 0;
    for (size_t i = 0; i < len; i++) {
        char c = src[i], suffix;
        switch (c) {
            case 0: suffix = '0'; break;
            case 10: suffix = 'n'; break;
            case 13: suffix = 'r'; break;
            case 26: suffix = 'Z'; break;
            case 34: case 39: case 92: suffix = c; break;
            default: out[used++] = c; continue;
        }
        out[used++] = 92;
        out[used++] = suffix;
    }
    out[used] = 0;
    return used;
}

int main(void) {
    const char *part = "0123456789abcdef";
    char plain[513] = "", mixed[513] = "", expected[529] = "", out[1025];
    for (int i = 0; i < 32; i++) strcat(plain, part);
    for (int i = 0; i < 8; i++) {
        strcat(mixed, "customer's note\n");
        strcat(expected, "customer\\'s note\\n");
        for (int j = 0; j < 3; j++) {
            strcat(mixed, part);
            strcat(expected, part);
        }
    }
    size_t total = 0;
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 4096; i++) {
        total += escape(out, plain, sizeof(plain) - 1);
        if (strcmp(out, plain)) return 1;
        total += escape(out, mixed, sizeof(mixed) - 1);
        if (strcmp(out, expected)) return 1;
    }
    clock_gettime(CLOCK_MONOTONIC, &end);
    long long ns = (long long)(end.tv_sec - start.tv_sec) * 1000000000 + end.tv_nsec - start.tv_nsec;
    printf("Test 1: %zu (expected 4259840)\nTotal time: %lld ns\n", total, ns);
    return total != 4259840;
}
