#include "../../../../src/vendor/yyjson/yyjson.c"
#include <stdio.h>
#include <time.h>

int main(void) {
    static const char row[] = "{\"id\":42,\"text\":\"café\",\"points\":[1.25,true,null]}";
    char input[2 + sizeof(row) * 256];
    size_t n = 0;
    input[n++] = '[';
    for (int i = 0; i < 256; ++i) {
        if (i) input[n++] = ',';
        memcpy(input + n, row, sizeof(row) - 1);
        n += sizeof(row) - 1;
    }
    input[n++] = ']';
    uint64_t count = 0;
    struct timespec start, finish;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 256; ++i) {
        yyjson_doc *doc = yyjson_read(input, n, 0);
        if (!doc) return 1;
        count += yyjson_arr_size(yyjson_doc_get_root(doc));
        yyjson_doc_free(doc);
    }
    clock_gettime(CLOCK_MONOTONIC, &finish);
    long long ns = (long long)(finish.tv_sec - start.tv_sec) * 1000000000LL +
                   finish.tv_nsec - start.tv_nsec;
    printf("Test 1: %llu (expected 65536)\n", (unsigned long long)count);
    printf("Total time: %lld ns\n", ns);
    return count != 65536;
}
