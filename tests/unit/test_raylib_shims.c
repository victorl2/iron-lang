/* Shims that are given what a program can give them (#1923): a format that
 * does not fit the value, an index outside a table, a material without
 * maps. */
#include "stdlib/iron_raylib.h"
#include "raylib/raylib.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Iron_String str(const char *s) { return iron_string_from_cstr(s, strlen(s)); }

static void expect(Iron_String actual, const char *s) {
    if (strcmp(iron_string_cstr(&actual), s) != 0) {
        fprintf(stderr, "expected [%s], got [%s]\n", s, iron_string_cstr(&actual));
        abort();
    }
    assert(iron_string_byte_len(&actual) == strlen(s));
    iron_string_release(&actual);
}

/* Each call takes ownership of nothing: release the format after it. */
static void format_i(const char *fmt, int32_t value, const char *want) {
    Iron_String f = str(fmt);
    expect(Iron_text_format_i(f, value), want);
    iron_string_release(&f);
}

static void format_f(const char *fmt, float value, const char *want) {
    Iron_String f = str(fmt);
    expect(Iron_text_format_f(f, value), want);
    iron_string_release(&f);
}

static void format_s(const char *fmt, const char *value, const char *want) {
    Iron_String f = str(fmt), v = str(value);
    expect(Iron_text_format_s(f, v), want);
    iron_string_release(&f);
    iron_string_release(&v);
}

static void formats(void) {
    /* What a program writes. */
    format_i("%d", 42, "42");
    format_i("%04d", 7, "0007");
    format_i("score: %5d!", -3, "score:    -3!");
    format_i("%-4d|", 7, "7   |");
    format_i("%+d", 7, "+7");
    format_i("%x", 255, "ff");
    format_i("%#X", 255, "0XFF");
    format_i("%o", 8, "10");
    format_i("%u", 7, "7");
    format_i("%i", 7, "7");
    format_i("%c", 'A', "A");
    format_i("%hd", 7, "7");
    format_i("%hhd", 7, "7");
    format_i("%.3d", 7, "007");
    format_i("%d%%", 50, "50%");
    format_i("100%%", 1, "100%");
    format_i("no conversion", 1, "no conversion");
    format_i("", 1, "");
    format_f("%.2f", 2.5f, "2.50");
    format_f("%f", 1.0f, "1.000000");
    format_f("%8.3f", 3.14159f, "   3.142");
    format_f("%e", 1.0f, "1.000000e+00");
    format_f("%g", 0.5f, "0.5");
    format_f("%lf", 2.0f, "2.000000");
    format_f("%.0f%%", 75.0f, "75%");
    format_s("[%s]", "ok", "[ok]");
    format_s("%5s|", "ab", "   ab|");
    format_s("%-5s|", "ab", "ab   |");
    format_s("%.1s", "ab", "a");
    format_s("%%s", "ab", "%s");

    /* A conversion for another type reads the value as that type. */
    format_i("%s", 42, "");
    format_i("%f", 42, "");
    format_i("%ld", 42, "");
    format_i("%lld", 42, "");
    format_i("%zd", 42, "");
    format_i("%p", 42, "");
    format_f("%d", 1.0f, "");
    format_f("%s", 1.0f, "");
    format_f("%Lf", 1.0f, "");
    format_s("%d", "x", "");
    format_s("%ls", "x", "");
    format_s("%c", "x", "");
    /* More conversions than values, a width or precision taken from an
     * argument, and a write through an argument. */
    format_i("%d %d", 1, "");
    format_i("%d %s", 1, "");
    format_s("%s%s%s%s", "x", "");
    format_i("%*d", 1, "");
    format_i("%.*d", 1, "");
    format_f("%.*f", 1.0f, "");
    format_s("%*s", "x", "");
    format_i("%n", 1, "");
    format_i("%d%n", 1, "");
    format_s("%s%n", "x", "");
    format_i("%1$d", 1, "");
    /* A format that ends inside a conversion, and one printf does not know. */
    format_i("%", 1, "");
    format_i("50%", 1, "");
    format_i("%-", 1, "");
    format_i("%5", 1, "");
    format_i("%5.", 1, "");
    format_i("%h", 1, "");
    format_i("%y", 1, "");
    format_i("% ", 1, "");
    /* A width or precision the buffer cannot hold. */
    format_i("%1024d", 1, "");
    format_i("%99999999999999999999d", 1, "");
    format_f("%.1024f", 1.0f, "");
    format_s("%2147483648s", "x", "");

    /* The largest width accepted fills the buffer and ends in the ellipsis. */
    Iron_String f = str("%1023d|"), wide = Iron_text_format_i(f, 1);
    assert(iron_string_byte_len(&wide) == 1023);
    assert(strcmp(iron_string_cstr(&wide) + 1020, "...") == 0);
    iron_string_release(&wide);
    iron_string_release(&f);
}

static void strings(void) {
    /* No window: raylib has no gamepad and no name for one. */
    for (int32_t pad = -3; pad < 8; pad++) expect(Iron_gamepad_get_name(pad), "");
    expect(Iron_gamepad_get_name(INT32_MAX), "");
    expect(Iron_gamepad_get_name(INT32_MIN), "");

    Iron_String mapping = str("03000000de280000ff11000001000000,Stand-in Pad,a:b0,b:b1,platform:Linux,");
    /* The platform without a window registers no mapping; the desktop one
     * returns how many it registered. */
    assert(Iron_gamepad_set_mappings(mapping) >= 0);
    iron_string_release(&mapping);

    char first[] = "dir/one.txt", second[] = "two";
    char *paths[] = {first, second, NULL};
    struct Iron_FilePathList list = {.count = 3, ._paths = paths};
    Iron_String one = Iron_filepathlist_get(list, 0);
    first[0] = 'D';  /* the result is a copy: the list's text can change or go */
    expect(one, "dir/one.txt");
    expect(Iron_filepathlist_get(list, 1), "two");
    expect(Iron_filepathlist_get(list, 2), "");
    expect(Iron_filepathlist_get(list, 3), "");
    expect(Iron_filepathlist_get(list, -1), "");
    expect(Iron_filepathlist_get(list, INT32_MAX), "");
    expect(Iron_filepathlist_get((struct Iron_FilePathList){.count = 4}, 0), "");
    assert(Iron_filepathlist_count(list) == 3);
}

static void materials(void) {
    struct Iron_Material none = {0}, receiver = {0};
    struct Iron_Texture no_texture = {0};
    /* A material without maps comes back as it was. */
    for (int32_t map = -1; map < 14; map++) {
        struct Iron_Material out = Iron_material_set_texture(receiver, &none, map, &no_texture);
        assert(memcmp(&out, &none, sizeof(out)) == 0);
    }
    /* A material with raylib's table of maps, made by hand:
     * Material.default needs a window (#1786) and this test has none. */
    struct Iron_Material material = {0};
    material._maps = MemAlloc(12 * sizeof(struct Iron_MaterialMap));
    assert(material._maps != NULL);
    struct Iron_MaterialMap *maps = material._maps;
    struct Iron_Texture texture = {.id = 0, .width = 7, .height = 9, .mipmaps = 1, .format = 7};
    /* raylib's table of maps has 12 entries. */
    int32_t outside[] = {-1, 12, 13, 4096, INT32_MAX, INT32_MIN};
    for (size_t i = 0; i < sizeof(outside)/sizeof(outside[0]); i++) {
        struct Iron_Material out = Iron_material_set_texture(receiver, &material, outside[i], &texture);
        assert(memcmp(&out, &material, sizeof(out)) == 0);
        for (int map = 0; map < 12; map++) assert(maps[map].texture.width != 7);
    }
    for (int32_t map = 0; map < 12; map++) {
        struct Iron_Material out = Iron_material_set_texture(receiver, &material, map, &texture);
        assert(out._maps == material._maps);
        assert(maps[map].texture.width == 7 && maps[map].texture.height == 9);
    }
    Iron_material_unload(material);
}

int main(void) {
    formats();
    strings();
    materials();
    return 0;
}
