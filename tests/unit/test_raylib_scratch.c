/* Compatibility with the vendored raylib 6 text conventions and exporters. */
#include "stdlib/iron_raylib.h"
#include "raylib/raylib.h"
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static Iron_String str(const char *s) { return iron_string_from_cstr(s, strlen(s)); }

static void expect(Iron_String actual, const char *s) {
    assert(iron_string_byte_len(&actual) == strlen(s));
    assert(strcmp(iron_string_cstr(&actual), s) == 0);
    iron_string_release(&actual);
}

static void text_results(void) {
    expect(Iron_text_format_i(str("%04d"), 7), "0007");
    expect(Iron_text_format_f(str("%.2f"), 2.5f), "2.50");
    expect(Iron_text_format_s(str("[%s]"), str("ok")), "[ok]");
    expect(Iron_text_subtext(str("raylib"), 3, 99), "lib");
    expect(Iron_text_replace(str("one-one"), str("one"), str("two")), "two-two");
    expect(Iron_text_replace(str("abc"), str(""), str("x")), "");
    expect(Iron_text_insert(str("abcde"), str("x"), 0), "xabcde");
    expect(Iron_text_insert(str("abcde"), str("x"), 1), "axbcde");
    expect(Iron_text_insert(str("abcde"), str("x"), 5), "abcdex");
    expect(Iron_text_insert(str("abcde"), str("1234567"), 2), "ab1234567cde");
    expect(Iron_text_insert(str("abcde"), str(""), 2), "abcde");
    expect(Iron_text_insert(str(""), str("x"), 0), "x");
    expect(Iron_text_insert(str("ab"), str("xyz"), 2), "abxyz");
    Iron_List_Iron_String parts = Iron_text_split(str(",x,,y,"), str(",unused"));
    assert(parts.count == 5);
    const char *fields[] = {"", "x", "", "y", ""};
    for (int i = 0; i < 5; i++) assert(strcmp(iron_string_cstr(&parts.items[i]), fields[i]) == 0);
    expect(Iron_text_join(parts, str(":")), ":x::y:");
    Iron_List_Iron_String_free(&parts);
    expect(Iron_text_to_upper(str("aZ_é")), "AZ_é");
    expect(Iron_text_to_lower(str("aZ_é")), "az_é");
    expect(Iron_text_to_pascal(str("some_name_2")), "SomeName2");
    expect(Iron_text_to_camel(str("Some_name_2")), "someName2");
    expect(Iron_text_to_snake(str("HTTPValue")), "h_t_t_p_value");
    expect(Iron_text_to_pascal(str("foo_Bar")), "FooBar");
    expect(Iron_text_to_camel(str("foo_Bar")), "fooBar");
    expect(Iron_text_to_pascal(str("one__two_-_three_")), "OneTwo-Three");
    expect(Iron_text_to_camel(str("one__two_-_three_")), "oneTwo-Three");
    expect(Iron_text_to_camel(str("one_élan")), "oneélan");
    expect(Iron_text_to_pascal(str("_one_two")), "_oneTwo");
    expect(Iron_text_to_camel(str("___")), "_");
    expect(Iron_text_to_camel(str("")), "");
    expect(Iron_text__codepoint_to_utf8(0x1f642), "🙂");
    int32_t no_codepoint[] = {0x110000, 0xd800, 0xdfff, -1, INT32_MIN};
    for (int i = 0; i < 5; i++) {
        expect(Iron_text__codepoint_to_utf8(no_codepoint[i]), "");
        assert(Iron_raylibfailure__code() != 0);
    }
    Iron_String nul = Iron_text__codepoint_to_utf8(0);
    assert(Iron_raylibfailure__code() == 0);
    assert(iron_string_byte_len(&nul) == 1 && iron_string_cstr(&nul)[0] == 0);
    int32_t cps[] = {'a', 0xe9, 0x20ac, 0x1f642, 0x110000, 'z', 0, 'x'};
    expect(Iron_text_load_utf8((Iron_List_int32_t){.items = cps, .count = 8}), "aé€🙂z");

    char long_text[1100];
    memset(long_text, 'a', sizeof(long_text)-1);
    long_text[sizeof(long_text)-1] = 0;
    Iron_String long_value = str(long_text);
    Iron_String formatted = Iron_text_format_s(str("%s"), long_value);
    assert(iron_string_byte_len(&formatted) == 1023);
    assert(strcmp(iron_string_cstr(&formatted) + 1020, "...") == 0);
    iron_string_release(&formatted);
    expect(Iron_text_insert(long_value, str("a"), 0), "");
    /* The longest results: 1022 bytes for insert, 1023 for the case functions. */
    long_text[1021] = 0;
    Iron_String nearly = str(long_text);
    Iron_String longest = Iron_text_insert(nearly, str("b"), 1000);
    assert(iron_string_byte_len(&longest) == 1022);
    assert(strspn(iron_string_cstr(&longest), "a") == 1000 && iron_string_cstr(&longest)[1000] == 'b');
    assert(strspn(iron_string_cstr(&longest) + 1001, "a") == 21);
    iron_string_release(&longest);
    iron_string_release(&nearly);
    iron_string_release(&long_value);
    char commas[130];
    memset(commas, ',', sizeof(commas)-2);
    memcpy(commas + sizeof(commas)-2, "z", 2);
    Iron_String many = str(commas);
    parts = Iron_text_split(many, str(""));
    assert(parts.count == 128 && iron_string_byte_len(&parts.items[127]) == 0);
    Iron_List_Iron_String_free(&parts);
    iron_string_release(&many);
}

static void paths(void) {
    expect(Iron_files_stem(str("dir\\a.b.c")), "a.b");
    expect(Iron_files_stem(str(".hidden")), ".hidden");
    expect(Iron_files_directory(str("rel/dir/f")), "./rel/dir");
    expect(Iron_files_directory(str("f")), "./");
    expect(Iron_files_directory(str("/f")), "/");
    expect(Iron_files_parent_directory(str("/one/two")), "/one");
    expect(Iron_files_parent_directory(str("C:\\one")), "C:\\");
    expect(Iron_files_parent_directory(str("abc")), "abc");
    char buf[4096];
    assert(getcwd(buf, sizeof(buf)));
    expect(Iron_files_working_directory(), buf);
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf)-1);
    assert(n > 0);
    buf[n] = 0;
    strrchr(buf, '/')[1] = 0;
    expect(Iron_files_application_directory(), buf);
}

static void digests(const char *input, const char *md5, const char *sha1, uint32_t crc) {
    Iron_List_uint8_t data = {.items = (uint8_t *)input, .count = (int64_t)strlen(input)};
    Iron_List_uint8_t m = Iron_files_compute_md5(data), s = Iron_files_compute_sha1(data);
    assert(m.count == 16 && s.count == 20);
    assert(Iron_files_compute_crc32(data) == crc);
    char hex[41];
    for (int i = 0; i < 16; i++) snprintf(hex + 2*i, 3, "%02x", m.items[i]);
    assert(strcmp(hex, md5) == 0);
    for (int i = 0; i < 20; i++) snprintf(hex + 2*i, 3, "%02x", s.items[i]);
    assert(strcmp(hex, sha1) == 0);
    free(m.items);
    free(s.items);
}

/* Check a known declaration and compare the complete output (including
 * banner, filename sanitization and line breaks) against the native exporter. */
static char *captured;
static bool capture(const char *path, const char *text) {
    assert(strcmp(path, "some-dir/my-data.h") == 0);
    free(captured);
    captured = strdup(text);
    assert(captured);
    return true;
}

static char *reference(const char *declaration) {
    assert(strstr(captured, declaration));
    char *result = captured;
    captured = NULL;
    SetSaveFileTextCallback(NULL);  /* the shim writes the file */
    return result;
}

static void compare(char *expected) {
    FILE *f = fopen("some-dir/my-data.h", "rb");
    assert(f);
    size_t size = strlen(expected);
    char *written = malloc(size + 2);
    assert(written);
    assert(fread(written, 1, size + 1, f) == size);
    assert(memcmp(expected, written, size) == 0);
    fclose(f);
    free(written);
    free(expected);
    SetSaveFileTextCallback(capture);
}

static void exporters(void) {
    uint8_t pixels[24] = {1, 2, 255};
    float coords[9] = {0, 0.25f, -1};
    unsigned short indices[] = {0, 1, 2};
    const char *file = "some-dir/my-data.h";
    Iron_String path = str(file);
    char here[4096], scratch[] = "/tmp/iron_raylib_scratch_XXXXXX";
    assert(getcwd(here, sizeof(here)) && mkdtemp(scratch) && chdir(scratch) == 0);
    assert(!Iron_files__export_data_as_code((Iron_List_uint8_t){.items=pixels, .count=24}, path));
    assert(Iron_raylibfailure__code() == 1);  /* File: there is no directory */
    assert(mkdir("some-dir", 0700) == 0);
    SetSaveFileTextCallback(capture);
    assert(ExportDataAsCode(pixels, sizeof(pixels), file));
    char *expected = reference("#define MY_DATA_DATA_SIZE     24");
    assert(Iron_files__export_data_as_code((Iron_List_uint8_t){.items=pixels, .count=24}, path));
    compare(expected);

    Image image = {pixels, 3, 2, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
    struct Iron_Image img = {0};
    memcpy(&img, &image, sizeof(image));
    assert(ExportImageAsCode(image, file));
    expected = reference("MY-DATA_DATA[24] = { 0x1,\n0x2, 0xff, ");
    assert(Iron_image__export_as_code(img, path));
    compare(expected);

    Wave wave = {24, 8000, 8, 1, pixels};
    for (int i = 0; i < 2; i++) {
        struct Iron_Wave mirror = {0};
        memcpy(&mirror, &wave, sizeof(wave));
        assert(ExportWaveAsCode(wave, file));
        expected = reference(i ? "0.0000f, 0.2500f, -1.0000f" : "MY-DATA_DATA[24] = { 0x1, 0x2");
        assert(Iron_wave__export_as_code(mirror, path));
        compare(expected);
        wave = (Wave){9, 8000, 32, 1, coords};
    }

    float tangents[12] = {1};
    Mesh mesh = {.vertexCount=3, .triangleCount=1, .vertices=coords, .texcoords=coords,
                 .texcoords2=coords, .normals=coords, .tangents=tangents, .colors=pixels, .indices=indices};
    struct Iron_Mesh mirror = {0};
    memcpy(&mirror, &mesh, sizeof(mesh));
    assert(ExportMeshAsCode(mesh, file));
    expected = reference("MY-DATA_INDEX_DATA[3] = { 0,\n1, 2 };");
    assert(Iron_mesh__export_as_code(mirror, path));
    compare(expected);
    SetSaveFileTextCallback(NULL);
    assert(unlink(file) == 0 && rmdir("some-dir") == 0 && chdir(here) == 0 && rmdir(scratch) == 0);
    iron_string_release(&path);
}

static void *worker(void *arg) {
    const char *word = arg;
    for (int i = 0; i < 1000; i++) {
        Iron_String value = str(word);
        expect(Iron_text_format_s(str("%s"), value), word);
        expect(Iron_files_stem(value), word);
        iron_string_release(&value);
    }
    return NULL;
}

int main(void) {
    text_results();
    paths();
    /* The vectors of RFC 1321, RFC 3174 and the CRC catalogue, and lengths
     * on both sides of where the padding needs another block. */
    digests("",
            "d41d8cd98f00b204e9800998ecf8427e",
            "da39a3ee5e6b4b0d3255bfef95601890afd80709", 0x00000000);
    digests("abc",
            "900150983cd24fb0d6963f7d28e17f72",
            "a9993e364706816aba3e25717850c26c9cd0d89d", 0x352441c2);
    digests("123456789",
            "25f9e794323b453885f5181f1b624d0b",
            "f7c3bc1d808e04732adf679965ccc34ca7ae3441", 0xcbf43926);
    digests("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
            "8215ef0796a20bcaaae116d3876c664a",
            "84983e441c3bd26ebaae4aa1f95129e5e54670f1", 0x171a3f5f);
    digests("12345678901234567890123456789012345678901234567890123456789012345678901234567890",
            "57edf4a22be3c955ac49da2e2107b67a",
            "50abf5706a150990a08b2c5ea40fa0e585554732", 0x7ca94a72);
    char letters[121];
    memset(letters, 'a', 120);
    letters[120] = 0;
    digests(letters,
            "5f61c0ccad4cac44c75ff505e1f1e537",
            "f34c1488385346a55709ba056ddd08280dd4c6d6", 0xd9987447);
    letters[119] = 0;
    digests(letters,
            "8a7bd0732ed6a28ce75f6dabc90e1613",
            "ee971065aaa017e0632a8ca6c77bb3bf8b1dfc56", 0x4144ebae);
    letters[65] = 0;
    digests(letters,
            "c743a45e0d2e6a95cb859adae0248435",
            "11655326c708d70319be2610e8a57d9a5b959d3b", 0xf33faf5d);
    letters[64] = 0;
    digests(letters,
            "014842d480b571495a4a0363793f7367",
            "0098ba824b5c16427bd7a1122a5a442a25ec644d", 0x89b46555);
    letters[63] = 0;
    digests(letters,
            "b06521f39153d618550606be297466d5",
            "03f09f5b158a7a8cdad920bddc29b81c18a551f5", 0x6824c5de);
    letters[56] = 0;
    digests(letters,
            "3b0c8ac703f828b04c6c197006d17218",
            "c2db330f6083854c99d4b5bfb6e8f29f201be699", 0x79790d37);
    letters[55] = 0;
    digests(letters,
            "ef1772b6dff9a122358552954ad0df65",
            "c1c8bbdc22796e28c0e15163d20899b65621d65a", 0xaadfe34e);
    exporters();
    pthread_t threads[4];
    char words[][8] = {"one", "two", "three", "four"};
    for (int i = 0; i < 4; i++) assert(pthread_create(&threads[i], NULL, worker, words[i]) == 0);
    for (int i = 0; i < 4; i++) pthread_join(threads[i], NULL);
    return 0;
}
