/* tests/fuzz/compress/fuzz_compress.c: the decoders and encoders of the
 * compress module (src/stdlib/iron_compress.c over zstd, lz4 and zlib)
 * on arbitrary bytes (#2694).
 *
 * One input is used in every way the module reads and writes:
 *
 *   1. As an archive, decompressed whole.
 *   2. As an archive in a file, through a reader in pieces whose size the
 *      first input byte picks. When (1) succeeded, the pieces are its
 *      bytes exactly; when it failed, the reader fails the same way.
 *   3. The same through read_line: it ends as (1) did, and the lines
 *      hold no more bytes than the data.
 *   4. When (1) succeeded, its data is compressed again and read back.
 *   5. As data: compressed whole at a level the second byte picks, and
 *      through a writer in pieces; both read back to the input.
 *
 * Every crash, ASan / UBSan report or failed check aborts.
 *
 * Built two ways:
 *   - with libFuzzer (IRON_ENABLE_FUZZING=ON), once per format
 *     (-DIRON_FUZZ_FORMAT=0|1|2|3): fuzz_compress_zstd, fuzz_compress_gzip,
 *     fuzz_compress_lz4, fuzz_compress_zlib. Seeds: tests/integration/compress/fixtures.
 *   - standalone (-DIRON_FUZZ_STANDALONE), in every build: it changes the
 *     seed files at random with a fixed seed and runs the same checks.
 *       test_compress_fuzz FORMAT ITERATIONS SEED SEED_DIR
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime/iron_runtime.h"
#include "stdlib/iron_compress.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fuzz_compress: check failed: %s (line %d)\n", #c, __LINE__); abort(); } } while (0)

static int  g_format = 0;
static char g_scratch[512];

static void scratch_init(void) {
    if (g_scratch[0]) return;
    const char *dir = getenv("IRON_FUZZ_TMP");
#ifdef _WIN32
    if (!dir) dir = getenv("TEMP");
    if (!dir) dir = ".";
    snprintf(g_scratch, sizeof(g_scratch), "%s\\iron-fuzz-compress-%d-%ld", dir, g_format,
             (long)Iron_os_pid());
#else
    if (!dir) {
        FILE *probe = fopen("/dev/shm/.iron-fuzz-probe", "wb");
        if (probe) {
            fclose(probe);
            remove("/dev/shm/.iron-fuzz-probe");
            dir = "/dev/shm";
        } else {
            dir = "/tmp";
        }
    }
    snprintf(g_scratch, sizeof(g_scratch), "%s/iron-fuzz-compress-%d-%ld", dir, g_format,
             (long)Iron_os_pid());
#endif
}

static Iron_String str_of(const uint8_t *data, size_t size) {
    Iron_String s;
    char *p;
    iron_string_alloc_bytes(&s, size, &p);
    if (size) memcpy(p, data, size);
    iron_string_seal_bytes(&s, size);
    return s;
}

static bool same(const Iron_String *a, const uint8_t *data, size_t size) {
    return iron_string_byte_len(a) == size &&
           (size == 0 || memcmp(iron_string_cstr(a), data, size) == 0);
}

static void put_file(const uint8_t *data, size_t size) {
    FILE *f = fopen(g_scratch, "wb");
    CHECK(f != NULL);
    if (size) CHECK(fwrite(data, 1, size, f) == size);
    CHECK(fclose(f) == 0);
}

/* The whole scratch file; the caller frees it. */
static uint8_t *get_file(size_t *size) {
    FILE *f = fopen(g_scratch, "rb");
    CHECK(f != NULL);
    size_t cap = 4096, len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    CHECK(buf != NULL);
    for (;;) {
        if (len == cap) {
            cap *= 2;
            buf = (uint8_t *)realloc(buf, cap);
            CHECK(buf != NULL);
        }
        size_t got = fread(buf + len, 1, cap - len, f);
        if (got == 0) break;
        len += got;
    }
    fclose(f);
    *size = len;
    return buf;
}

/* The level the byte picks, among the cheap ones and the highest. */
static int64_t level_of(uint8_t pick) {
    static const int64_t zstd[] = { 1, 3, 5, 19 }, gzip[] = { 1, 6, 9, 4 }, lz4[] = { 1, 2, 3, 12 };
    const int64_t *levels = g_format == IRON_COMPRESS_ZSTD ? zstd : g_format == IRON_COMPRESS_LZ4 ? lz4 : gzip;
    return levels[pick & 3];
}

/* `data` compressed whole and through a writer reads back to itself. */
static void as_data(const uint8_t *data, size_t size, uint8_t pick, size_t piece) {
    int64_t level = level_of(pick);
    Iron_String plain = str_of(data, size);
    Iron_String packed = Iron_compressnative_compress(g_format, plain, level);
    CHECK(Iron_compressnative_status() == IRON_COMPRESS_OK);
    Iron_String back = Iron_compressnative_decompress(g_format, packed);
    CHECK(Iron_compressnative_status() == IRON_COMPRESS_OK);
    CHECK(same(&back, data, size));
    iron_string_release(&back);
    iron_string_release(&packed);

    int fd = iron_filehandle_open(g_scratch, strlen(g_scratch), 1 /* OpenMode.Write */);
    CHECK(fd >= 0);
    int64_t stamp = iron_filehandle_stamp(fd);
    int64_t writer = Iron_compressnative_writer_open(g_format, fd, stamp, level);
    CHECK(writer != 0);
    for (size_t at = 0; at < size; at += piece) {
        size_t n = size - at < piece ? size - at : piece;
        Iron_String part = str_of(data + at, n);
        CHECK(Iron_compressnative_writer_write(writer, part) == IRON_COMPRESS_OK);
        iron_string_release(&part);
    }
    CHECK(Iron_compressnative_writer_finish(writer) == IRON_COMPRESS_OK);
    CHECK(Iron_compressnative_writer_finish(writer) == IRON_COMPRESS_CLOSED);
    Iron_compressnative_free(writer);
    iron_filehandle_close(fd, stamp);
    size_t written_size;
    uint8_t *written = get_file(&written_size);
    Iron_String archive = str_of(written, written_size);
    free(written);
    back = Iron_compressnative_decompress(g_format, archive);
    CHECK(Iron_compressnative_status() == IRON_COMPRESS_OK);
    CHECK(same(&back, data, size));
    iron_string_release(&back);
    iron_string_release(&archive);
    iron_string_release(&plain);
}

static void as_archive(const uint8_t *data, size_t size, size_t piece) {
    Iron_String input = str_of(data, size);
    Iron_String whole = Iron_compressnative_decompress(g_format, input);
    int64_t whole_status = Iron_compressnative_status();
    CHECK(whole_status >= IRON_COMPRESS_OK && whole_status <= IRON_COMPRESS_NO_MEMORY);
    CHECK(whole_status == IRON_COMPRESS_OK || iron_string_byte_len(&whole) == 0);
    size_t whole_len = iron_string_byte_len(&whole);
    const uint8_t *whole_bytes = (const uint8_t *)iron_string_cstr(&whole);

    put_file(data, size);
    for (int by_lines = 0; by_lines < 2; by_lines++) {
        int fd = iron_filehandle_open(g_scratch, strlen(g_scratch), 0 /* OpenMode.Read */);
        CHECK(fd >= 0);
        int64_t stamp = iron_filehandle_stamp(fd);
        int64_t reader = Iron_compressnative_reader_open(g_format, fd, stamp);
        CHECK(reader != 0);
        size_t total = 0;
        int64_t status;
        for (;;) {
            Iron_String part = by_lines ? Iron_compressnative_reader_line(reader)
                                        : Iron_compressnative_reader_read(reader, (int64_t)piece);
            status = Iron_compressnative_status();
            size_t n = iron_string_byte_len(&part);
            if (status != IRON_COMPRESS_OK) {
                CHECK(n == 0);
                iron_string_release(&part);
                break;
            }
            if (!by_lines) {
                if (n == 0) {
                    iron_string_release(&part);
                    break;
                }
                CHECK(n <= piece);
                if (whole_status == IRON_COMPRESS_OK) {
                    CHECK(total + n <= whole_len);
                    CHECK(memcmp(whole_bytes + total, iron_string_cstr(&part), n) == 0);
                }
            }
            total += n;
            iron_string_release(&part);
        }
        if (whole_status == IRON_COMPRESS_OK) {
            CHECK(status == (by_lines ? IRON_COMPRESS_NO_LINE : IRON_COMPRESS_OK));
            if (by_lines) CHECK(total <= whole_len);
            else CHECK(total == whole_len);
        } else {
            CHECK(status == whole_status);
        }
        /* The failure stays: the next call reports it again. */
        Iron_String again = by_lines ? Iron_compressnative_reader_line(reader)
                                     : Iron_compressnative_reader_read(reader, (int64_t)piece);
        CHECK(Iron_compressnative_status() == status && iron_string_byte_len(&again) == 0);
        iron_string_release(&again);
        Iron_compressnative_close(reader);
        again = Iron_compressnative_reader_read(reader, 1);
        CHECK(Iron_compressnative_status() == IRON_COMPRESS_CLOSED);
        iron_string_release(&again);
        Iron_compressnative_free(reader);
        iron_filehandle_close(fd, stamp);
    }

    if (whole_status == IRON_COMPRESS_OK && whole_len <= ((size_t)1 << 20)) {
        Iron_String packed = Iron_compressnative_compress(g_format, whole, 1);
        CHECK(Iron_compressnative_status() == IRON_COMPRESS_OK);
        Iron_String back = Iron_compressnative_decompress(g_format, packed);
        CHECK(Iron_compressnative_status() == IRON_COMPRESS_OK);
        CHECK(same(&back, whole_bytes, whole_len));
        iron_string_release(&back);
        iron_string_release(&packed);
    }
    iron_string_release(&whole);
    iron_string_release(&input);
}

static int one_input(const uint8_t *data, size_t size) {
    static const size_t pieces[] = { 1, 2, 3, 7, 64, 1000, 4096, 65536, 100000, 2000000 };
    scratch_init();
    uint8_t a = size > 0 ? data[0] : 0, b = size > 1 ? data[1] : 0;
    size_t piece = pieces[a % (sizeof(pieces) / sizeof(pieces[0]))];
    /* One byte at a time is kept for small results: a zip bomb of a few
     * hundred bytes decodes to megabytes. */
    as_archive(data, size, piece);
    if (size <= 65536) as_data(data, size, b, piece < 7 ? 7 : piece);
    return 0;
}

#ifndef IRON_FUZZ_STANDALONE

#ifndef IRON_FUZZ_FORMAT
#error "IRON_FUZZ_FORMAT: 0 zstd, 1 gzip, 2 lz4, 3 zlib"
#endif

int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc; (void)argv;
    iron_runtime_init(0, NULL);
    g_format = IRON_FUZZ_FORMAT;
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    return one_input(data, size);
}

#else  /* IRON_FUZZ_STANDALONE */

#define MAX_SEEDS 64
#define MAX_INPUT 70000

static uint64_t g_rng;
static uint64_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}
static size_t below(size_t n) { return n ? (size_t)(rnd() % n) : 0; }

int main(int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: %s zstd|gzip|lz4|zlib ITERATIONS SEED SEED_DIR\n", argv[0]);
        return 2;
    }
    static const char *const names[] = { "zstd", "gzip", "lz4", "zlib" };
    /* The seed files of the format, by name (no directory listing: the
     * same program runs on every platform). */
    static const char *const files[4][8] = {
        { "text.txt.zst", "text-19.zst", "text-nocheck.zst", "empty.txt.zst", "two-frames.zst",
          "skippable.zst", "text-dict.zst", NULL },
        { "text.txt.gz", "text-n9.gz", "empty.txt.gz", "two-members.gz", NULL },
        { "text.txt.lz4", "text-hc.lz4", "text-bd.lz4", "empty.txt.lz4", "two-frames.lz4",
          "skippable.lz4", "legacy.lz4", NULL },
        { "text.txt.zz", "empty.txt.zz", "text-dict.zz", NULL },
    };
    g_format = -1;
    for (int i = 0; i < 4; i++)
        if (strcmp(argv[1], names[i]) == 0) g_format = i;
    if (g_format < 0) return 2;
    long iterations = strtol(argv[2], NULL, 10);
    g_rng = (uint64_t)strtoull(argv[3], NULL, 10) * 0x9E3779B97F4A7C15ull + 0x2694;
    iron_runtime_init(0, NULL);
    scratch_init();

    static uint8_t *seeds[MAX_SEEDS];
    static size_t seed_len[MAX_SEEDS];
    int nseeds = 0;
    for (int i = 0; files[g_format][i]; i++) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", argv[4], files[g_format][i]);
        FILE *f = fopen(path, "rb");
        if (!f) {
            fprintf(stderr, "fuzz_compress: no seed file %s\n", path);
            return 2;
        }
        seeds[nseeds] = (uint8_t *)malloc(MAX_INPUT);
        seed_len[nseeds] = fread(seeds[nseeds], 1, MAX_INPUT, f);
        fclose(f);
        nseeds++;
    }
    /* Archives this build writes are seeds too: of text, of bytes that do
     * not compress, of nothing. */
    for (int kind = 0; kind < 3 && nseeds < MAX_SEEDS; kind++) {
        uint8_t plain[3000];
        size_t n = kind == 2 ? 0 : sizeof(plain);
        for (size_t i = 0; i < n; i++)
            plain[i] = kind == 0 ? (uint8_t)("0123456789,ESM0\n"[i % 16]) : (uint8_t)rnd();
        Iron_String s = str_of(plain, n);
        Iron_String packed = Iron_compressnative_compress(g_format, s, kind == 0 ? 3 : 1);
        CHECK(Iron_compressnative_status() == IRON_COMPRESS_OK);
        seed_len[nseeds] = iron_string_byte_len(&packed);
        seeds[nseeds] = (uint8_t *)malloc(MAX_INPUT);
        memcpy(seeds[nseeds], iron_string_cstr(&packed), seed_len[nseeds]);
        nseeds++;
        iron_string_release(&packed);
        iron_string_release(&s);
    }

    uint8_t *input = (uint8_t *)malloc(MAX_INPUT + 512);
    long accepted = 0;
    for (long it = 0; it < iterations; it++) {
        int pick = (int)below((size_t)nseeds);
        size_t len = seed_len[pick];
        memcpy(input, seeds[pick], len);
        int edits = it % 16 == 0 ? 0 : 1 + (int)below(3);
        for (int e = 0; e < edits; e++) {
            size_t at = below(len + 1);
            switch (below(7)) {
            case 0: if (len) input[at % len] = (uint8_t)rnd(); break;
            case 1: if (len) input[at % len] ^= (uint8_t)(1u << below(8)); break;
            case 2: {  /* delete */
                size_t n = 1 + below(8);
                if (at + n > len) n = len - at;
                memmove(input + at, input + at + n, len - at - n);
                len -= n;
                break;
            }
            case 3: {  /* insert */
                size_t n = 1 + below(8);
                if (len + n > MAX_INPUT) break;
                memmove(input + at + n, input + at, len - at);
                for (size_t i = 0; i < n; i++) input[at + i] = (uint8_t)rnd();
                len += n;
                break;
            }
            case 4: len = at; break;  /* cut */
            case 5: {  /* a piece of another seed */
                int other = (int)below((size_t)nseeds);
                size_t from = below(seed_len[other] + 1);
                size_t n = below(200);
                if (from + n > seed_len[other]) n = seed_len[other] - from;
                if (len + n > MAX_INPUT) break;
                memmove(input + at + n, input + at, len - at);
                memcpy(input + at, seeds[other] + from, n);
                len += n;
                break;
            }
            default: {  /* a 32-bit field set to an extreme */
                static const uint32_t extremes[] = { 0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x00010000 };
                uint32_t v = extremes[below(6)];
                if (len >= 4) memcpy(input + at % (len - 3), &v, 4);
                break;
            }
            }
        }
        one_input(input, len);
        Iron_String probe = str_of(input, len);
        Iron_String out = Iron_compressnative_decompress(g_format, probe);
        if (Iron_compressnative_status() == IRON_COMPRESS_OK) accepted++;
        iron_string_release(&out);
        iron_string_release(&probe);
    }
    remove(g_scratch);
    free(input);
    for (int i = 0; i < nseeds; i++) free(seeds[i]);
    printf("compress fuzz OK: %s, %ld inputs, %ld of them valid archives\n", names[g_format],
           iterations, accepted);
    return 0;
}

#endif
