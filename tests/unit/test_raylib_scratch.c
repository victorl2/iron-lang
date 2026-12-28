/* Compatibility with the vendored raylib 6 text conventions and exporters. */
#include "stdlib/iron_raylib.h"
#include "raylib/raylib.h"
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    expect(Iron_text_insert(str("abcde"), str("x"), 6), "");
    expect(Iron_text_insert(str("abcde"), str("x"), -1), "");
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
    expect(Iron_text_codepoint_to_utf8(0x1f642), "🙂");
    expect(Iron_text_codepoint_to_utf8(0x110000), "");
    Iron_String nul = Iron_text_codepoint_to_utf8(0);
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

static void digests(const char *input, const char *md5, const uint32_t sha1[5]) {
    Iron_List_uint8_t data = {.items = (uint8_t *)input, .count = (int64_t)strlen(input)};
    Iron_List_uint8_t m = Iron_files_compute_md5(data), s = Iron_files_compute_sha1(data);
    assert(m.count == 16 && s.count == 20);
    char hex[33];
    for (int i = 0; i < 16; i++) snprintf(hex + 2*i, 3, "%02x", m.items[i]);
    assert(strcmp(hex, md5) == 0);
    assert(memcmp(s.items, sha1, 20) == 0);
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
    return result;
}

static void compare(char *expected) {
    assert(strcmp(expected, captured) == 0);
    free(expected);
}

static void exporters(void) {
    uint8_t pixels[24] = {1, 2, 255};
    float coords[9] = {0, 0.25f, -1};
    unsigned short indices[] = {0, 1, 2};
    const char *file = "some-dir/my-data.h";
    Iron_String path = str(file);
    SetSaveFileTextCallback(capture);
    assert(ExportDataAsCode(pixels, sizeof(pixels), file));
    char *expected = reference("#define MY_DATA_DATA_SIZE     24");
    assert(Iron_files_export_data_as_code((Iron_List_uint8_t){.items=pixels, .count=24}, path));
    compare(expected);

    Image image = {pixels, 3, 2, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
    struct Iron_Image img = {0};
    memcpy(&img, &image, sizeof(image));
    assert(ExportImageAsCode(image, file));
    expected = reference("MY-DATA_DATA[24] = { 0x1,\n0x2, 0xff, ");
    assert(Iron_image_export_as_code(img, path));
    compare(expected);

    Wave wave = {24, 8000, 8, 1, pixels};
    for (int i = 0; i < 2; i++) {
        struct Iron_Wave mirror = {0};
        memcpy(&mirror, &wave, sizeof(wave));
        assert(ExportWaveAsCode(wave, file));
        expected = reference(i ? "0.0000f, 0.2500f, -1.0000f" : "MY-DATA_DATA[24] = { 0x1, 0x2");
        assert(Iron_wave_export_as_code(mirror, path));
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
    assert(Iron_mesh_export_as_code(mirror, path));
    compare(expected);
    SetSaveFileTextCallback(NULL);
    free(captured);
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
    digests("abc", "900150983cd24fb0d6963f7d28e17f72",
            (uint32_t[]){0xa9993e36,0x4706816a,0xba3e2571,0x7850c26c,0x9cd0d89d});
    digests("", "d41d8cd98f00b204e9800998ecf8427e",
            (uint32_t[]){0xda39a3ee,0x5e6b4b0d,0x3255bfef,0x95601890,0xafd80709});
    digests("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
            "8215ef0796a20bcaaae116d3876c664a",
            (uint32_t[]){0x84983e44,0x1c3bd26e,0xbaae4aa1,0xf95129e5,0xe54670f1});
    digests("12345678901234567890123456789012345678901234567890123456789012345678901234567890",
            "57edf4a22be3c955ac49da2e2107b67a",
            (uint32_t[]){0x50abf570,0x6a150990,0xa08b2c5e,0xa40fa0e5,0x85554732});
    exporters();
    pthread_t threads[4];
    char words[][8] = {"one", "two", "three", "four"};
    for (int i = 0; i < 4; i++) assert(pthread_create(&threads[i], NULL, worker, words[i]) == 0);
    for (int i = 0; i < 4; i++) pthread_join(threads[i], NULL);
    return 0;
}
