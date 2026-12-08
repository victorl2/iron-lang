#include "../../../http/vendor/picohttpparser/picohttpparser.c"
#include <stdio.h>
#include <strings.h>
#include <time.h>

static size_t lookup(const char *buf, size_t len, const char *name, const char *expected) {
    struct phr_header fields[12];
    size_t count = sizeof(fields) / sizeof(fields[0]);
    if (phr_parse_headers(buf, len, fields, &count, 0) < 0) return 0;
    for (size_t i = 0; i < count; i++) {
        if (fields[i].name_len == strlen(name) && !strncasecmp(fields[i].name, name, strlen(name))) {
            return fields[i].value_len == strlen(expected) &&
                   !memcmp(fields[i].value, expected, fields[i].value_len) ? fields[i].value_len : 0;
        }
    }
    return 0;
}

int main(void) {
    const char *via = "X-Forwarded-For: 192.0.2.1, 198.51.100.8\r\n";
    char headers[512] = "Accept-Language: en\r\n";
    for (int i = 0; i < 8; i++) strcat(headers, via);
    strcat(headers, "Content-Type: application/json\r\n\r\n");
    size_t len = strlen(headers), total = 0;
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 8192; i++) {
        total += lookup(headers, len, "accept-language", "en");
        total += lookup(headers, len, "content-type", "application/json");
    }
    clock_gettime(CLOCK_MONOTONIC, &end);
    long long ns = (long long)(end.tv_sec - start.tv_sec) * 1000000000 + end.tv_nsec - start.tv_nsec;
    printf("Test 1: %zu (expected 147456)\nTotal time: %lld ns\n", total, ns);
    return total != 147456;
}
