/* Shims that are given what a program can give them (#1923): a format that
 * does not fit the value, an index outside a table, a material without
 * maps; and every index, offset and count of the binding with numbers
 * outside its range (#1944). CI runs this under AddressSanitizer and
 * UndefinedBehaviorSanitizer. */
#include "stdlib/iron_raylib.h"
#include "raylib/raylib.h"
#include "raylib/rgestures.h"
#undef NDEBUG
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>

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

    /* raylib's buffer has 1024 bytes and cuts what is longer. */
    Iron_String f = str("%5000d|"), wide = Iron_text_format_i(f, 1);
    assert(iron_string_byte_len(&wide) == 5001);
    assert(strcmp(iron_string_cstr(&wide) + 4998, " 1|") == 0);
    iron_string_release(&wide);
    iron_string_release(&f);
}

/* A statement that must stop the program runs in a child, and its message
 * is compared. */
static pid_t stop_child;

/* In the child: -1. In the parent: where the child's errors are read. */
static int start_child(void) {
    int fds[2];
    assert(pipe(fds) == 0);
    fflush(NULL);
    stop_child = fork();
    assert(stop_child >= 0);
    if (stop_child != 0) {
        close(fds[1]);
        return fds[0];
    }
    dup2(fds[1], STDERR_FILENO);
    close(fds[0]);
    close(fds[1]);
    return -1;
}

static void expect_stop(int fd, const char *want, int line) {
    char text[4096];
    size_t len = 0;
    ssize_t n;
    while (len < sizeof(text) - 1 && (n = read(fd, text + len, sizeof(text) - 1 - len)) > 0) len += (size_t)n;
    text[len] = '\0';
    close(fd);
    int status;
    assert(waitpid(stop_child, &status, 0) == stop_child);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT || !strstr(text, want)) {
        fprintf(stderr, "line %d: expected a stop with [%s], got status %d and [%s]\n", line, want, status, text);
        abort();
    }
}

/* A number outside its range (#1888). `want` is what follows "iron: ". */
#define REFUSES(statement, want) do { \
        int fd_ = start_child(); \
        if (fd_ < 0) { statement; _exit(0); } \
        expect_stop(fd_, "iron: " want, __LINE__); \
    } while (0)

/* A format that is not of the value stops the program (#1888). */
static void bad_formats(void) {
    /* A conversion for another type reads the value as that type. */
    REFUSES(format_i("%s", 42, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%f", 42, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%ld", 42, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%lld", 42, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%zd", 42, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%p", 42, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_f("%d", 1.0f, ""), "Text.format_f with a format that does not take a");
    REFUSES(format_f("%s", 1.0f, ""), "Text.format_f with a format that does not take a");
    REFUSES(format_f("%Lf", 1.0f, ""), "Text.format_f with a format that does not take a");
    REFUSES(format_s("%d", "x", ""), "Text.format_s with a format that does not take a");
    REFUSES(format_s("%ls", "x", ""), "Text.format_s with a format that does not take a");
    REFUSES(format_s("%c", "x", ""), "Text.format_s with a format that does not take a");
    /* More conversions than values, a width or precision taken from an
     * argument, and a write through an argument. */
    REFUSES(format_i("%d %d", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%d %s", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_s("%s%s%s%s", "x", ""), "Text.format_s with a format that does not take a");
    REFUSES(format_i("%*d", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%.*d", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_f("%.*f", 1.0f, ""), "Text.format_f with a format that does not take a");
    REFUSES(format_s("%*s", "x", ""), "Text.format_s with a format that does not take a");
    REFUSES(format_i("%n", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%d%n", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_s("%s%n", "x", ""), "Text.format_s with a format that does not take a");
    REFUSES(format_i("%1$d", 1, ""), "Text.format_i with a format that does not take a");
    /* A format that ends inside a conversion, and one printf does not know. */
    REFUSES(format_i("%", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("50%", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%-", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%5", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%5.", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%h", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%y", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("% ", 1, ""), "Text.format_i with a format that does not take a");
    /* A width or precision nobody means. */
    REFUSES(format_i("%10000000d", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_i("%99999999999999999999d", 1, ""), "Text.format_i with a format that does not take a");
    REFUSES(format_f("%.10000000f", 1.0f, ""), "Text.format_f with a format that does not take a");
    REFUSES(format_s("%2147483648s", "x", ""), "Text.format_s with a format that does not take a");
}

/* The last lookup found something, or nothing (RaylibFailure, #1888). */
static bool found_it(void) { return Iron_raylibfailure__code() == 0; }

static void strings(void) {
    /* No window: raylib has no gamepad and no name for one. */
    for (int32_t pad = 0; pad < 4; pad++) {
        expect(Iron_gamepad__get_name(pad), "");
        assert(!found_it());
    }
    REFUSES(Iron_gamepad__get_name(4), "Gamepad.get_name with gamepad outside 0 to 3\n  gamepad: 4\n");

    Iron_String mapping = str("03000000de280000ff11000001000000,Stand-in Pad,a:b0,b:b1,platform:Linux,");
    /* The platform without a window registers no mapping; the desktop one
     * returns how many it registered. */
    assert(Iron_gamepad__set_mappings(mapping) >= 0);
    iron_string_release(&mapping);
}

/* What raylib holds of a drop, in place of a window (the linker sends the
 * shims here with --wrap). As in raylib, the paths of the list it returns
 * are its own. */
static FilePathList dropped;

FilePathList __wrap_LoadDroppedFiles(void) { return dropped; }

void __wrap_UnloadDroppedFiles(FilePathList files) {
    for (unsigned int i = 0; i < files.count; i++) free(files.paths[i]);
    free(files.paths);
    dropped = (FilePathList){0};
}

static void drop(const char *one, const char *two) {
    if (dropped.count > 0) __wrap_UnloadDroppedFiles(dropped);  /* as the GLFW callback does */
    dropped.count = 2;
    dropped.paths = calloc(2, sizeof(char *));
    dropped.paths[0] = strdup(one);
    dropped.paths[1] = strdup(two);
}

/* The paths of a drop are the program's, and taking them ends the drop. */
static void dropped_paths(void) {
    drop("a", "b");
    Iron_List_Iron_String first = Iron_files_load_dropped();
    assert(dropped.count == 0 && first.count == 2);
    Iron_List_Iron_String none = Iron_files_load_dropped();
    assert(none.count == 0);
    drop("c", "d");
    assert(strcmp(iron_string_cstr(&first.items[0]), "a") == 0);
    assert(strcmp(iron_string_cstr(&first.items[1]), "b") == 0);
    Iron_List_Iron_String second = Iron_files_load_dropped();
    assert(second.count == 2 && strcmp(iron_string_cstr(&second.items[1]), "d") == 0);
    Iron_List_Iron_String_free(&first);
    Iron_List_Iron_String_free(&none);
    Iron_List_Iron_String_free(&second);
}

/* The bytes of a file, and a file of given bytes. */
static Iron_List_uint8_t file_bytes(const char *path) {
    int size = 0;
    unsigned char *data = LoadFileData(path, &size);
    assert(data != NULL && size > 0);
    Iron_List_uint8_t out = {.items = malloc((size_t)size), .count = size, .capacity = size};
    assert(out.items != NULL);
    memcpy(out.items, data, (size_t)size);
    UnloadFileData(data);
    return out;
}
static bool file_of(Iron_String path, Iron_List_uint8_t bytes) {
    return SaveFileData(iron_string_cstr(&path), bytes.items, (int)bytes.count);
}

/* Numbers a program can give where a small index is expected. */
static const int32_t far_out[] = {
    INT32_MIN, -100000000, -65536, -4097, -1024, -129, -33, -9, -8, -5, -4, -2, -1,
    4, 5, 8, 9, 12, 32, 33, 64, 127, 128, 255, 256, 512, 1024, 4096, 65536, 100000000, INT32_MAX,
};
#define FAR_OUT (sizeof(far_out) / sizeof(far_out[0]))

/* raylib's tables: 4 gamepads of 32 buttons and 8 axes (#1944). A number
 * that is no gamepad stops the program (#1888). */
static void gamepads(void) {
    int32_t no_pad[] = {INT32_MIN, -1, 4, INT32_MAX};
    for (size_t i = 0; i < 4; i++) {
        int32_t pad = no_pad[i];
        REFUSES(Iron_gamepad_is_available(pad), "Gamepad.is_available with gamepad outside 0 to 3");
        REFUSES(Iron_gamepad__get_name(pad), "Gamepad.get_name with gamepad outside 0 to 3");
        REFUSES(Iron_gamepad_get_axis_count(pad), "Gamepad.get_axis_count with gamepad outside 0 to 3");
        REFUSES(Iron_gamepad_get_axis_movement(pad, 0), "Gamepad.get_axis_movement with gamepad outside 0 to 3");
        REFUSES(Iron_gamepad_set_vibration(pad, 1, 1, 1), "Gamepad.set_vibration with gamepad outside 0 to 3");
        REFUSES(Iron_gamepad_is_button_pressed(pad, 1), "Gamepad.is_button_pressed with gamepad outside 0 to 3");
        REFUSES(Iron_gamepad_is_button_down(pad, 1), "Gamepad.is_button_down with gamepad outside 0 to 3");
        REFUSES(Iron_gamepad_is_button_released(pad, 1), "Gamepad.is_button_released with gamepad outside 0 to 3");
        REFUSES(Iron_gamepad_is_button_up(pad, 1), "Gamepad.is_button_up with gamepad outside 0 to 3");
    }
    /* A gamepad of the table, with a button or an axis outside its row. */
    for (int32_t pad = 0; pad < 4; pad++) {
        assert(!Iron_gamepad_is_available(pad));  /* none is connected */
        assert(Iron_gamepad_get_axis_count(pad) == 0);
        for (size_t i = 0; i < FAR_OUT; i++) {
            int32_t n = far_out[i];
            if (n < 0 || n >= 32) {
                assert(!Iron_gamepad_is_button_pressed(pad, n));
                assert(!Iron_gamepad_is_button_down(pad, n));
                assert(!Iron_gamepad_is_button_released(pad, n));
                assert(!Iron_gamepad_is_button_up(pad, n));
            }
            if (n < 0 || n >= 8) assert(Iron_gamepad_get_axis_movement(pad, n) == 0.0f);
        }
        for (int32_t axis = 0; axis < 8; axis++) {
            float rest = (axis == 4 || axis == 5) ? -1.0f : 0.0f;
            assert(Iron_gamepad_get_axis_movement(pad, axis) == rest);
        }
    }
}

/* raylib's table has 8 touch points (#1944). */
static void touches(void) {
    for (size_t i = 0; i < FAR_OUT; i++) {
        int32_t index = far_out[i];
        if (index >= 0 && index < 8) continue;
        REFUSES(Iron_touch_get_position(index), "Touch.get_position with index outside 0 to 7");
        REFUSES(Iron_touch_get_point_id(index), "Touch.get_point_id with index outside 0 to 7");
    }
    for (int32_t index = 0; index < 8; index++) {
        struct Iron_Vector2 at = Iron_touch_get_position(index);
        assert(at.x == 0.0f && at.y == 0.0f);  /* no window: nothing was touched */
        assert(Iron_touch_get_point_id(index) == 0);
    }
}

typedef Iron_Tuple_Int32_Int32 (*codepoint_reader)(Iron_String, int32_t);

static void codepoint(codepoint_reader read, Iron_String text, int32_t offset,
                      int32_t want, int32_t want_size) {
    Iron_Tuple_Int32_Int32 got = read(text, offset);
    if (got.v0 != want || got.v1 != want_size) {
        fprintf(stderr, "offset %d: expected (%d, %d), got (%d, %d)\n",
                (int)offset, (int)want, (int)want_size, (int)got.v0, (int)got.v1);
        abort();
    }
}

/* Different values of a range, given in either order and as wide as Int32. */
static void sequences(void) {
    struct { uint32_t count; int32_t min, max; } asked[] = {
        {0, 1, 5}, {5, 1, 5}, {5, 5, 1}, {1, 7, 7}, {8, INT32_MIN, INT32_MAX}, {8, INT32_MAX, INT32_MIN},
    };
    for (size_t i = 0; i < sizeof(asked) / sizeof(asked[0]); i++) {
        int32_t low = asked[i].min < asked[i].max ? asked[i].min : asked[i].max;
        int32_t high = asked[i].min < asked[i].max ? asked[i].max : asked[i].min;
        Iron_List_int32_t got = Iron_random_load_sequence(asked[i].count, asked[i].min, asked[i].max);
        assert(got.count == asked[i].count);
        for (int64_t a = 0; a < got.count; a++) {
            assert(got.items[a] >= low && got.items[a] <= high);
            for (int64_t b = 0; b < a; b++) assert(got.items[a] != got.items[b]);
        }
        free(got.items);
    }
    /* The whole range of Int32 (#1974): max - min left int, and the values
     * came from a part of it. 64 values lie on both sides of each quarter
     * but once in 10^8 seeds, and the seed is fixed. */
    Iron_random_set_seed(1974);
    int32_t least = INT32_MAX, most = INT32_MIN;
    for (int i = 0; i < 64; i++) {
        int32_t value = i % 2 ? Iron_random_get_value(INT32_MIN, INT32_MAX) : Iron_random_get_value(INT32_MAX, INT32_MIN);
        if (value < least) least = value;
        if (value > most) most = value;
    }
    assert(least < INT32_MIN / 2 && most > INT32_MAX / 2);
    for (int i = 0; i < 1000; i++) {
        int32_t value = Iron_random_get_value(-2000000000, 2000000000);
        assert(value >= -2000000000 && value <= 2000000000);
        assert(Iron_random_get_value(-3, -3) == -3);
    }
    /* A long sequence, every value of its range once. Comparing each value
     * with all before it took minutes (#1974). */
    enum { long_count = 1 << 20 };
    Iron_List_int32_t all = Iron_random_load_sequence(long_count, 1, long_count);
    unsigned char *seen = calloc(long_count + 1, 1);
    assert(all.count == long_count && seen);
    for (int64_t i = 0; i < all.count; i++) {
        assert(all.items[i] >= 1 && all.items[i] <= long_count && !seen[all.items[i]]);
        seen[all.items[i]] = 1;
    }
    free(seen);
    free(all.items);
    REFUSES(Iron_random_load_sequence(6, 1, 5), "Random.load_sequence with count outside 0 to 5\n  count: 6\n");
    REFUSES(Iron_random_load_sequence(6, 5, 1), "Random.load_sequence with count outside 0 to 5\n  count: 6\n");
}

/* The byte offsets of Text.codepoint_at, codepoint_next and
 * codepoint_previous (#1944). The text is copied to the heap with nothing
 * after its terminator, so a read past either end is one AddressSanitizer
 * sees. */
static void codepoints_of(const char *bytes) {
    size_t len = strlen(bytes);
    char *heap = malloc(len + 1);
    assert(heap != NULL);
    memcpy(heap, bytes, len + 1);
    Iron_String text = iron_string_from_cstr(heap, len);
    free(heap);
    codepoint_reader readers[] = {Iron_text_codepoint_at, Iron_text_codepoint_next,
                                  Iron_text_codepoint_previous};
    for (size_t r = 0; r < 3; r++) {
        int32_t outside[] = {INT32_MIN, -100000000, -1, (int32_t)len + 1, INT32_MAX};
        for (size_t i = 0; i < 5; i++) REFUSES(readers[r](text, outside[i]), "Text.codepoint_");
        /* Every offset inside: the bytes consumed stay inside the text. */
        for (int32_t offset = 0; offset <= (int32_t)len; offset++) {
            Iron_Tuple_Int32_Int32 got = readers[r](text, offset);
            if (r == 2) assert(got.v1 >= 0 && got.v1 <= offset);
            else if (r == 0) assert(got.v1 >= 0 && (size_t)(offset + got.v1) <= len + 1);
            else assert(got.v1 >= 1 && got.v1 <= 4);
        }
    }
    codepoint(Iron_text_codepoint_previous, text, 0, 0, 0);
    codepoint(Iron_text_codepoint_at, text, (int32_t)len, 0, 1);
    codepoint(Iron_text_codepoint_next, text, (int32_t)len, 0, 1);
    iron_string_release(&text);
}

static void codepoints(void) {
    Iron_String abc = str("abc");
    codepoint(Iron_text_codepoint_next, abc, 0, 'a', 1);
    codepoint(Iron_text_codepoint_next, abc, 2, 'c', 1);
    codepoint(Iron_text_codepoint_next, abc, 3, 0, 1);       /* the terminator */
    REFUSES(Iron_text_codepoint_next(abc, 100000000),  /* the report */
            "Text.codepoint_next with offset outside 0 to 3\n  offset: 100000000\n");
    codepoint(Iron_text_codepoint_at, abc, 1, 'b', 1);
    REFUSES(Iron_text_codepoint_at(abc, 4), "Text.codepoint_at with offset outside 0 to 3\n  offset: 4\n");
    codepoint(Iron_text_codepoint_previous, abc, 3, 'c', 1);
    codepoint(Iron_text_codepoint_previous, abc, 1, 'a', 1);
    codepoint(Iron_text_codepoint_previous, abc, 0, 0, 0);
    REFUSES(Iron_text_codepoint_previous(abc, -1),
            "Text.codepoint_previous with offset outside 0 to 3\n  offset: -1\n");
    iron_string_release(&abc);

    /* "aé€😀": 1, 2, 3 and 4 bytes. */
    Iron_String mixed = str("a\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80");
    codepoint(Iron_text_codepoint_next, mixed, 1, 0xe9, 2);
    codepoint(Iron_text_codepoint_next, mixed, 3, 0x20ac, 3);
    codepoint(Iron_text_codepoint_next, mixed, 6, 0x1f600, 4);
    codepoint(Iron_text_codepoint_at, mixed, 6, 0x1f600, 4);
    codepoint(Iron_text_codepoint_previous, mixed, 10, 0x1f600, 4);
    codepoint(Iron_text_codepoint_previous, mixed, 6, 0x20ac, 3);
    codepoint(Iron_text_codepoint_previous, mixed, 3, 0xe9, 2);
    codepoint(Iron_text_codepoint_previous, mixed, 1, 'a', 1);
    iron_string_release(&mixed);

    codepoints_of("");
    codepoints_of("abc");
    codepoints_of("a\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80");
    /* Text that starts with continuation bytes: the walk back stops at the
     * start. Text that ends inside a sequence: the decoders stop at the end. */
    codepoints_of("\x80\x80\x80");
    codepoints_of("\x80");
    codepoints_of("a\xf0");
    codepoints_of("a\xf0\x9f");
    codepoints_of("a\xf0\x9f\x98");
    codepoints_of("\xe2\x82");
    codepoints_of("\xc3");
    codepoints_of("\xff\xfe\xfd");
}

/* A list as the compiler passes it: `count` items copied to the heap with
 * nothing after them. */
static Iron_List_uint8_t bytes_of(const void *data, size_t count) {
    Iron_List_uint8_t list = {0};
    if (count == 0) return list;
    list.items = malloc(count);
    assert(list.items != NULL);
    memcpy(list.items, data, count);
    list.count = list.capacity = (int64_t)count;
    return list;
}

static const struct Iron_Color white = {255, 255, 255, 255};

static bool image_is_empty(struct Iron_Image image) {
    return image._data == 0 || image.width == 0 || image.height == 0;
}

/* The `data_size` that comes with a list of bytes is the program's
 * number: the loaders read that many bytes, and never more than the list
 * holds (#1944). */
static void sizes_with_lists(void) {
    struct Iron_Image none = {0};
    struct Iron_Image picture = Iron_image_color(none, 16, 16, white);
    assert(!image_is_empty(picture));
    Iron_String png = str(".png");
    Iron_List_uint8_t file = Iron_image__export_to_memory(picture, png);
    assert(file.count > 32);

    /* The whole file with its own size, and with a size larger than it. */
    int32_t sizes[] = {(int32_t)file.count, (int32_t)file.count + 1, 100000000, INT32_MAX};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        Iron_List_uint8_t whole = bytes_of(file.items, (size_t)file.count);
        struct Iron_Image loaded = Iron_image__load_from_memory(png, whole);
        assert(loaded.width == 16 && loaded.height == 16);
        Iron_image_unload(loaded);
        Iron_Tuple_Image_Int32 anim = Iron_image__load_anim_from_memory(png, whole);
        assert(anim.v0.width == 16 && anim.v1 == 1);
        Iron_image_unload(anim.v0);
        free(whole.items);
    }
    /* The first half of the file: a decoder told there is more reads on. */
    Iron_List_uint8_t half = bytes_of(file.items, (size_t)file.count / 2);
    int32_t claims[] = {(int32_t)file.count, 100000000, INT32_MAX, 0, -1, INT32_MIN};
    for (size_t i = 0; i < sizeof(claims) / sizeof(claims[0]); i++) {
        assert(image_is_empty(Iron_image__load_from_memory(png, half)));
        assert(image_is_empty(Iron_image__load_anim_from_memory(png, half).v0));
    }
    /* An empty list, one that kept its buffer included. */
    Iron_List_uint8_t cleared = half;
    cleared.count = 0;
    Iron_List_uint8_t empty = {0};
    assert(image_is_empty(Iron_image__load_from_memory(png, cleared)));
    assert(image_is_empty(Iron_image__load_from_memory(png, empty)));
    assert(image_is_empty(Iron_image__load_anim_from_memory(png, empty).v0));

    /* A font: no decoder is named for these bytes, so what is checked is
     * that nothing is read; the font is raylib's default, which without a
     * window has no glyphs. */
    Iron_List_int32_t no_codepoints = {0};
    struct Iron_Font font = Iron_font__from_memory(png, half, 32, no_codepoints);
    assert(font.glyphCount == 0);
    font = Iron_font__from_memory(png, empty, 32, no_codepoints);
    assert(font.glyphCount == 0);
    Iron_List_Iron_GlyphInfo glyphs = Iron_font__load_data(empty, 32, no_codepoints, 0);
    assert(glyphs.count == 0 && glyphs.items == NULL);
    glyphs = Iron_font__load_data(cleared, 32, no_codepoints, 0);
    assert(glyphs.count == 0 && glyphs.items == NULL);

    /* A list raylib's int cannot count: nothing of it is read. */
    Iron_List_uint8_t huge = half;
    int64_t counts[] = {(int64_t)INT32_MAX + 1, 3000000000LL, 4294967296LL + 5, INT64_MAX};
    Iron_String path = str("/nonexistent-directory/iron-1944");
    for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
        huge.count = huge.capacity = counts[i];
        assert(Iron_files_compress(huge).count == 0);
        assert(Iron_files__decompress(huge).count == 0);
        assert(Iron_files_compute_crc32(huge) == 0);
    }
    iron_string_release(&path);

    free(half.items);
    free(file.items);
    iron_string_release(&png);
    Iron_image_unload(picture);
}

/* The default font before a window is empty: it has no glyph table, and a
 * glyph is looked up in it all the same (#1944). */
static void fonts(void) {
    struct Iron_Font failed = {0};
    int32_t codepoints[] = {0, 'A', '?', -1, INT32_MAX, INT32_MIN};
    for (size_t i = 0; i < sizeof(codepoints) / sizeof(codepoints[0]); i++) {
        Iron_font__get_glyph_index(failed, codepoints[i]);
        assert(!found_it());
        struct Iron_GlyphInfo glyph = Iron_font__get_glyph_info(failed, codepoints[i]);
        assert(!found_it());
        assert(glyph.value == 0 && glyph.image._data == 0 && glyph.image.width == 0);
        struct Iron_Rectangle rec = Iron_font__get_glyph_atlas_rec(failed, codepoints[i]);
        assert(!found_it());
        assert(rec.x == 0 && rec.y == 0 && rec.width == 0 && rec.height == 0);
    }
}

/* Glyphs for Font.gen_image_atlas, made by hand: each has a grayscale
 * image of `width` by `height`. */
static Iron_List_Iron_GlyphInfo glyphs_of(int64_t count, int32_t width, int32_t height) {
    Iron_List_Iron_GlyphInfo list = {0};
    list.items = calloc((size_t)count, sizeof(struct Iron_GlyphInfo));
    assert(list.items != NULL);
    list.count = list.capacity = count;
    for (int64_t i = 0; i < count; i++) {
        struct Iron_GlyphInfo *glyph = &list.items[i];
        glyph->value = 'A' + (int)i;
        glyph->image.width = width;
        glyph->image.height = height;
        glyph->image.mipmaps = 1;
        glyph->image.format = PIXELFORMAT_UNCOMPRESSED_GRAYSCALE;
        void *pixels = MemAlloc((unsigned int)(width * height));
        assert(pixels != NULL);
        memset(pixels, 200, (size_t)(width * height));
        memcpy(&glyph->image._data, &pixels, sizeof(pixels));
    }
    return list;
}

static void no_atlas(Iron_List_Iron_GlyphInfo glyphs, int32_t font_size, int32_t padding,
                     int32_t pack_method) {
    struct Iron_Font no_font = {0};
    Iron_Tuple_Image__Rectangle_ atlas =
        Iron_font_gen_image_atlas(no_font, glyphs, font_size, padding, pack_method);
    if (!image_is_empty(atlas.v0) || atlas.v1.count != 0 || atlas.v1.items != NULL) {
        fprintf(stderr, "an atlas for size %d, padding %d, method %d\n",
                (int)font_size, (int)padding, (int)pack_method);
        abort();
    }
}

static void atlases(void) {
    struct Iron_Font no_font = {0};
    Iron_List_Iron_GlyphInfo glyphs = glyphs_of(26, 6, 9);
    /* What a program asks for. */
    for (int32_t method = 0; method < 2; method++) {
        for (int32_t padding = 0; padding < 5; padding++) {
            Iron_Tuple_Image__Rectangle_ atlas =
                Iron_font_gen_image_atlas(no_font, glyphs, 10, padding, method);
            assert(!image_is_empty(atlas.v0));
            assert(atlas.v1.count == 26);
            for (int64_t i = 0; i < 26; i++) {
                struct Iron_Rectangle rec = atlas.v1.items[i];
                assert(rec.width == 6 && rec.height == 9);
                assert(rec.x >= 0 && rec.x + rec.width <= (float)atlas.v0.width);
                assert(rec.y >= 0 && rec.y + rec.height <= (float)atlas.v0.height);
            }
            free(atlas.v1.items);
            Iron_image_unload(atlas.v0);
        }
    }
    /* A font size smaller than the glyphs: rows are added and the atlas
     * doubles its height, inside what was allocated. */
    for (int32_t size = 1; size < 10; size++) {
        Iron_Tuple_Image__Rectangle_ atlas = Iron_font_gen_image_atlas(no_font, glyphs, size, 0, 0);
        assert(!image_is_empty(atlas.v0) && atlas.v1.count == 26);
        free(atlas.v1.items);
        Iron_image_unload(atlas.v0);
    }
    /* Large numbers that still fit: an atlas, or none, and nothing read or
     * written outside one. */
    for (int32_t size = 16; size <= 1048576; size *= 4) {
        for (int32_t method = 0; method < 2; method++) {
            Iron_Tuple_Image__Rectangle_ atlas =
                Iron_font_gen_image_atlas(no_font, glyphs, size, size / 16, method);
            assert(image_is_empty(atlas.v0) ? atlas.v1.count == 0 : atlas.v1.count == 26);
            free(atlas.v1.items);
            Iron_image_unload(atlas.v0);
        }
    }
    /* Numbers the atlas arithmetic cannot hold, a packing method raylib
     * does not have, and no glyphs. */
    int32_t sizes[] = {0, -1, -10, INT32_MIN, 10000000, 100000000, INT32_MAX};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        no_atlas(glyphs, sizes[i], 0, 0);
        no_atlas(glyphs, sizes[i], 0, 1);
        no_atlas(glyphs, sizes[i], 4, 0);
    }
    int32_t paddings[] = {-1, -4, INT32_MIN, 100000, 50000000, 1073741824, INT32_MAX};
    for (size_t i = 0; i < sizeof(paddings) / sizeof(paddings[0]); i++) {
        no_atlas(glyphs, 10, paddings[i], 0);
        no_atlas(glyphs, 10, paddings[i], 1);
    }
    int32_t methods[] = {-1, 2, 3, INT32_MAX, INT32_MIN};
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) no_atlas(glyphs, 10, 0, methods[i]);
    Iron_List_Iron_GlyphInfo cleared = glyphs, empty = {0};
    cleared.count = 0;
    no_atlas(cleared, 10, 0, 0);
    no_atlas(empty, 10, 0, 0);
    no_atlas(empty, 10, 0, 1);

    Iron_font_unload_data(no_font, glyphs);
    free(glyphs.items);
}

/* Model.set_mesh_material with ids outside the model's tables (#1944). The
 * model is made by hand: loading one needs a window. */
static void mesh_materials(void) {
    struct Iron_Model model = {0};
    model.meshCount = 3;
    model.materialCount = 2;
    model._meshMaterial = MemAlloc(3 * sizeof(int));
    assert(model._meshMaterial != NULL);
    int *table = model._meshMaterial;
    for (size_t i = 0; i < FAR_OUT; i++) {
        int32_t n = far_out[i];
        if (n >= 0 && n < 3) continue;
        REFUSES(Iron_model_set_mesh_material(model, n, 1), "Model.set_mesh_material with mesh_id outside 0 to 2");
        REFUSES(Iron_model_set_mesh_material(model, 1, n), "Model.set_mesh_material with material_id outside 0 to 1");
    }
    assert(table[0] == 0 && table[1] == 0 && table[2] == 0);
    for (int32_t mesh = 0; mesh < 3; mesh++) {
        struct Iron_Model out = Iron_model_set_mesh_material(model, mesh, 1);
        assert(out._meshMaterial == model._meshMaterial && table[mesh] == 1);
    }
    struct Iron_Model none = {0};
    REFUSES(Iron_model_set_mesh_material(none, 0, 0),
            "Model.set_mesh_material with mesh_id, where there is nothing to choose from\n  mesh_id: 0\n");
    MemFree(table);
}

static Iron_List_float floats_of(size_t count) {
    Iron_List_float list = {0};
    if (count == 0) return list;
    list.items = calloc(count, sizeof(float));
    assert(list.items != NULL);
    list.count = list.capacity = (int64_t)count;
    return list;
}

static void no_callback(void *env) { (void)env; }

/* The counts and sizes of the audio functions (#1944): a size with a list
 * of bytes, a sample size raylib has no format for, a frame count with a
 * list of samples, and the handles of loads that failed. The device is
 * miniaudio's null one. */
/* Waves whose bytes do not fit 32 bits (#1974). The memory of the large
 * wave is not touched but at its end, so it costs nothing until WaveCopy. */
static void long_waves(void) {
    const unsigned int frames = (1u << 29) + 8;  /* times 8 bits is 2^32 + 64 */
    Wave wave = {.frameCount = frames, .sampleRate = 8000, .sampleSize = 8, .channels = 1};
    wave.data = calloc(frames, 1);
    assert(wave.data);
    memcpy((unsigned char *)wave.data + (frames - 8), "the end", 8);
    Wave copy = WaveCopy(wave);
    assert(copy.frameCount == frames && memcmp((unsigned char *)copy.data + (frames - 8), "the end", 8) == 0);
    UnloadWave(copy);
    WaveCrop(&wave, (int)(frames - 8), (int)frames);  /* read the first frames */
    assert(wave.frameCount == 8 && memcmp(wave.data, "the end", 8) == 0);

    /* One frame a second becomes one second of the device's rate: a sound
     * of more than 4 GiB, and one whose frames alone leave 32 bits. */
    unsigned char quiet[100000];
    memset(quiet, 128, sizeof(quiet));
    assert(IsAudioDeviceReady());
    unsigned int seconds[] = {20000, 100000};
    for (size_t i = 0; i < 2; i++) {
        Wave slow = {.frameCount = seconds[i], .sampleRate = 1, .sampleSize = 8, .channels = 1, .data = quiet};
        Sound none = LoadSoundFromWave(slow);
        assert(none.stream.buffer == NULL && none.frameCount == 0);
    }
    UnloadWave(wave);
}

static void audio(const char *wav_path) {
    struct Iron_Wave no_wave = {0};
    struct Iron_Sound no_sound = {0};
    struct Iron_Music no_music = {0};
    struct Iron_AudioStream no_stream = {0};
    Iron_Closure callback = {.env = NULL, .fn = no_callback};
    Iron_List_float ten = floats_of(10);

    /* Handles of failed loads, with no device and with one. */
    for (int pass = 0; pass < 2; pass++) {
        struct Iron_Sound alias = Iron_sound__alias(no_sound);
        assert(alias.stream._buffer == NULL && alias.frameCount == 0);
        Iron_sound_update(no_sound, ten, 10);
        Iron_music_seek(no_music, 1.0f);
        Iron_audiostream_update(no_stream, ten, 10);
        Iron_audiostream_attach_processor(no_stream, callback);
        Iron_audiostream_detach_processor(no_stream);
        if (pass == 0) Iron_audio__init();
    }
    assert(Iron_audio_is_ready());
    long_waves();

    Iron_String path = str(wav_path), wav = str(".wav");
    struct Iron_Wave wave = Iron_wave__load(path);
    assert(wave.frameCount > 0 && wave._data != NULL);

    /* Wave.format: the wave comes back as it was for a format raylib
     * cannot hold. */
    int32_t sizes[] = {0, 1, 7, 9, 12, 15, 24, 31, 33, 64, -8, -16, INT32_MIN, INT32_MAX};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        struct Iron_Wave same = Iron_wave_format(wave, 22050, sizes[i], 1);
        assert(memcmp(&same, &wave, sizeof(same)) == 0);
    }
    int32_t rates[] = {0, -1, INT32_MIN};
    for (size_t i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        struct Iron_Wave same = Iron_wave_format(wave, rates[i], 16, 2);
        assert(memcmp(&same, &wave, sizeof(same)) == 0);
    }
    /* A rate whose result does not fit raylib's 32-bit byte count. */
    assert((uint64_t)wave.frameCount * 254 * 4 * (INT32_MAX / wave.sampleRate) > (uint64_t)UINT32_MAX);
    struct Iron_Wave too_long = Iron_wave_format(wave, INT32_MAX, 32, 254);
    assert(memcmp(&too_long, &wave, sizeof(wave)) == 0);
    int32_t channels[] = {0, -1, 255, 65536, INT32_MIN, INT32_MAX};
    for (size_t i = 0; i < sizeof(channels) / sizeof(channels[0]); i++) {
        struct Iron_Wave same = Iron_wave_format(wave, 22050, 16, channels[i]);
        assert(memcmp(&same, &wave, sizeof(same)) == 0);
    }
    struct Iron_Wave empty_wave = Iron_wave_format(no_wave, 22050, 16, 1);
    assert(memcmp(&empty_wave, &no_wave, sizeof(no_wave)) == 0);
    int32_t formats[][3] = {{22050, 16, 1}, {44100, 32, 2}, {48000, 16, 2}};
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        wave = Iron_wave_format(wave, formats[i][0], formats[i][1], formats[i][2]);
        assert(wave.sampleRate == (unsigned)formats[i][0] && wave.sampleSize == (unsigned)formats[i][1] &&
               wave.channels == (unsigned)formats[i][2] && wave.frameCount > 0);
    }

    /* A size with a list of bytes. */
    Iron_List_uint8_t file = file_bytes(iron_string_cstr(&path));
    assert(file.count > 64);
    Iron_List_uint8_t whole = bytes_of(file.items, (size_t)file.count);
    struct Iron_Wave loaded = Iron_wave__load_from_memory(wav, whole);
    assert(loaded.frameCount > 0);
    Iron_wave_unload(loaded);
    free(whole.items);
    Iron_List_uint8_t half = bytes_of(file.items, (size_t)file.count / 2);
    loaded = Iron_wave__load_from_memory(wav, half);
    Iron_wave_unload(loaded);
    struct Iron_Music music = Iron_music__load_from_memory(wav, half);
    Iron_music_unload(music);
    Iron_List_uint8_t no_bytes = {0};
    assert(Iron_wave__load_from_memory(wav, no_bytes).frameCount == 0);
    assert(Iron_music__load_from_memory(wav, no_bytes)._ctxData == NULL);
    free(half.items);
    free(file.items);

    /* Sound.update: frames of two Float32, as many as the sound and the
     * list hold. */
    struct Iron_Sound sound = Iron_sound__from_wave(&wave);
    assert(sound.stream._buffer != NULL && sound.frameCount > 0);
    int32_t frames = (int32_t)sound.frameCount;
    Iron_List_float all = floats_of((size_t)frames * 2), more = floats_of((size_t)frames * 2 + 64);
    int32_t counts[] = {INT32_MAX, 100000000, frames + 1, frames, 1, 0, -1, INT32_MIN};
    for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
        Iron_sound_update(sound, all, counts[i]);
        Iron_sound_update(sound, more, counts[i]);
        Iron_sound_update(sound, ten, counts[i]);
        Iron_sound_update(sound, (Iron_List_float){0}, counts[i]);
    }
    free(all.items);
    free(more.items);
    Iron_sound_unload(sound);

    /* AudioStream.load: 8, 16 and 32 bits a sample. */
    uint32_t bits[] = {0, 1, 7, 12, 24, 33, 64, 4096, UINT32_MAX};
    for (size_t i = 0; i < sizeof(bits) / sizeof(bits[0]); i++) {
        struct Iron_AudioStream stream = Iron_audiostream__load(44100, bits[i], 2);
        assert(stream._buffer == NULL && !Iron_audiostream_is_valid(stream));
    }
    /* AudioStream.update: no more frames than the list has, with the
     * default buffer and with the sizes a program can ask for. */
    int32_t buffer_sizes[] = {0, -1, INT32_MIN, 0x20000001, INT32_MAX, (1 << 20) + 1, 64, 4096};
    for (size_t b = 0; b < sizeof(buffer_sizes) / sizeof(buffer_sizes[0]); b++) {
        Iron_audiostream_set_buffer_size_default(no_stream, buffer_sizes[b]);
        uint32_t good[] = {8, 16, 32};
        for (size_t g = 0; g < 3; g++) {
            struct Iron_AudioStream stream = Iron_audiostream__load(44100, good[g], 2);
            assert(stream._buffer != NULL);
            int32_t wanted[] = {INT32_MAX, 100000000, 4097, 4096, 65, 64, 21, 20, 6, 5, 1, 0, -1, INT32_MIN};
            for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
                Iron_audiostream_update(stream, ten, wanted[i]);
                Iron_audiostream_update(stream, (Iron_List_float){0}, wanted[i]);
            }
            Iron_audiostream_unload(stream);
        }
    }
    Iron_audiostream_set_buffer_size_default(no_stream, 0);

    wave = Iron_wave_format(wave, 8000, 8, 1);
    assert(wave.sampleRate == 8000 && wave.sampleSize == 8 && wave.channels == 1);
    Iron_wave_unload(wave);
    Iron_audio_close();
    free(ten.items);
    iron_string_release(&path);
    iron_string_release(&wav);
}

static bool same_image(struct Iron_Image a, struct Iron_Image b) {
    return memcmp(&a, &b, sizeof(a)) == 0;
}

/* An image of w by h whose pixel (x, y) is {x, y, 7, 255}, in `format`. */
static struct Iron_Image numbered(int32_t w, int32_t h, int32_t format) {
    struct Iron_Image image = Iron_image_color((struct Iron_Image){0}, w, h, white);
    uint8_t *at = (uint8_t *)image._data;
    for (int32_t i = 0; i < w * h; i++) {
        at[i * 4] = (uint8_t)(i % w);
        at[i * 4 + 1] = (uint8_t)(i / w);
        at[i * 4 + 2] = 7;
    }
    return format == image.format ? image : Iron_image_format(image, format);
}

static void pixel_is(struct Iron_Image image, int32_t x, int32_t y, int r, int g) {
    struct Iron_Color c = Iron_image_get_color(image, x, y);
    if (c.r != r || c.g != g) {
        fprintf(stderr, "pixel (%d, %d): expected (%d, %d), got (%d, %d)\n", x, y, r, g, c.r, c.g);
        abort();
    }
}

/* Every byte of the image, all levels, is the image's to read. */
static void whole(struct Iron_Image image) {
    struct Iron_Image copy = Iron_image_copy(image);
    assert(copy.width == image.width && copy.height == image.height);
    assert(copy.mipmaps == image.mipmaps && copy.format == image.format);
    Iron_image_unload(copy);
}

static struct Iron_Rectangle rect(float x, float y, float w, float h) {
    return (struct Iron_Rectangle){x, y, w, h};
}

/* Rectangles and points that are not on the image, and the values a float
 * can have that are no position (#1971). */
static const float odd[] = {
    0.0f, 0.4f, 0.9f, 1.0f, 2.2f, 3.0f, 7.9f, 8.0f, 9.0f, 100.0f, 70000.0f, 2.0e9f, 2147483648.0f, 1.0e30f,
    -0.4f, -1.0f, -3.0f, -100.0f, -2.0e9f, -2147483648.0f, -1.0e30f, INFINITY, -INFINITY, NAN,
};
#define ODDS (sizeof(odd) / sizeof(odd[0]))

/* Whether a side from `start` of `length` has a whole pixel on 0..`end`. */
static bool on_side(double start, double length, double end) {
    if (start < 0) { length = (float)(length + start); start = 0; }
    if (start + length > end) length = end - start;
    return start < end && length >= 1;
}

static void image_rectangles(void) {
    struct Iron_Color red = {255, 0, 0, 255};
    struct Iron_Image image = numbered(8, 6, 7);
    struct Iron_Image none = {0};

    /* The part on the image. */
    struct Iron_Image part = Iron_image_from_rectangle(image, rect(0, 0, 1000, 1000));
    assert(part.width == 8 && part.height == 6);
    pixel_is(part, 7, 5, 7, 5);
    Iron_image_unload(part);
    part = Iron_image_from_rectangle(image, rect(-2, 4, 5, 100));
    assert(part.width == 3 && part.height == 2);
    pixel_is(part, 2, 1, 2, 5);
    Iron_image_unload(part);
    part = Iron_image_from_rectangle(image, rect(6, 1, 2, 3));
    assert(part.width == 2 && part.height == 3);
    pixel_is(part, 0, 0, 6, 1);
    pixel_is(part, 1, 2, 7, 3);
    Iron_image_unload(part);
    REFUSES(Iron_image_from_rectangle(image, rect(8, 0, 1, 1)),
            "Image.from_rectangle: the rectangle 8,0 1x1 has no pixel on the image (8x6)\n");
    REFUSES(Iron_image_from_rectangle(image, rect(5, 0, -10, 4)), "Image.from_rectangle: the rectangle 5,0 -10x4");
    REFUSES(Iron_image_from_rectangle(image, rect(NAN, 0, 4, 4)), "Image.from_rectangle: the rectangle ");
    assert(image_is_empty(Iron_image_from_rectangle(none, rect(0, 0, 4, 4))));

    struct Iron_Image cut = Iron_image_crop(Iron_image_copy(image), rect(0, 0.9f, 8, 2.2f));
    assert(cut.width == 8 && cut.height == 2);
    whole(cut);
    Iron_image_unload(cut);
    REFUSES(Iron_image_crop(image, rect(5, 0, -10, 4)),
            "Image.crop: the rectangle 5,0 -10x4 has no pixel on the image (8x6)\n");
    cut = Iron_image_crop(Iron_image_copy(image), rect(2, 3, 100, 100));
    assert(cut.width == 6 && cut.height == 3);
    pixel_is(cut, 5, 2, 7, 5);
    Iron_image_unload(cut);

    /* What is left of a width is rounded as a float: 33, where a double has
     * 32.9999998. */
    struct Iron_Image strip = Iron_image_color(none, 40, 2, white);
    part = Iron_image_from_rectangle(strip, rect(-7.8f, 0, 40.8f, 2));
    assert(part.width == 33);
    Iron_image_unload(part);
    strip = Iron_image_draw_rectangle_rec(strip, rect(-7.8f, 0, 40.8f, 2), red);
    pixel_is(strip, 32, 1, 255, 0);
    pixel_is(strip, 33, 1, 255, 255);
    Iron_image_unload(strip);

    /* A size a float does not hold. */
    struct Iron_Image wide = Iron_image_color(none, 16777219, 1, white);
    part = Iron_image_from_rectangle(wide, rect(0, 0, 1.0e9f, 1));
    assert(part.width == 16777219);
    Iron_image_unload(part);
    wide = Iron_image_resize_canvas(wide, 16777221, 1, 1, 0, red);
    assert(wide.width == 16777221);
    pixel_is(wide, 16777219, 0, 255, 255);
    pixel_is(wide, 16777220, 0, 255, 0);
    wide = Iron_image_draw_rectangle_rec(wide, rect(0, 0, 1.0e9f, 1), red);
    Iron_image_unload(wide);

    /* A picture in a picture: scaled, over an edge, into itself. */
    struct Iron_Image canvas = Iron_image_color(none, 8, 6, white);
    canvas = Iron_image_draw(canvas, &image, rect(1, 2, 3, 2), rect(-1, 5, 3, 2), white);
    pixel_is(canvas, 0, 5, 2, 2);
    pixel_is(canvas, 1, 5, 3, 2);
    pixel_is(canvas, 2, 5, 255, 255);
    pixel_is(canvas, 0, 4, 255, 255);
    canvas = Iron_image_draw(canvas, &image, rect(4, 4, 100, 100), rect(6, 0, 4, 2), white);
    pixel_is(canvas, 6, 0, 4, 4);
    pixel_is(canvas, 7, 1, 5, 5);
    canvas = Iron_image_draw(canvas, &image, rect(0, 0, 1, 1), rect(0, 0, 4, 3), white);
    pixel_is(canvas, 3, 2, 0, 0);
    pixel_is(canvas, 4, 2, 255, 255);
    canvas = Iron_image_draw(canvas, &canvas, rect(0, 0, 8, 6), rect(1, 0, 8, 6), white);
    Iron_image_unload(canvas);

    for (int32_t format = 1; format <= 13; format++) {
        struct Iron_Image from = numbered(8, 6, format), to = numbered(8, 6, 14 - format);
        from = Iron_image_mipmaps(from);
        to = Iron_image_mipmaps(to);
        for (size_t i = 0; i < ODDS; i++) {
            for (size_t j = 0; j < ODDS; j++) {
                struct Iron_Rectangle across = rect(odd[i], 1, odd[j], 2), down = rect(1, odd[i], 2, odd[j]);
                if (on_side(odd[i], odd[j], 8)) {
                    part = Iron_image_from_rectangle(from, across);
                    whole(part);
                    Iron_image_unload(part);
                }
                if (on_side(odd[i], odd[j], 6)) {
                    part = Iron_image_crop(Iron_image_copy(from), down);
                    whole(part);
                    Iron_image_unload(part);
                }
                to = Iron_image_draw_rectangle_rec(to, across, red);
                to = Iron_image_draw_rectangle_rec(to, down, red);
                to = Iron_image_draw_rectangle_lines(to, across, 1 << (i + 7), red);
                to = Iron_image_draw_rectangle_v(to, (struct Iron_Vector2){odd[i], odd[j]},
                                                 (struct Iron_Vector2){odd[j], odd[i]}, red);
                /* Destination sizes that are no reason to make a large image. */
                float size = fabsf(odd[j]) < 1000 || fabsf(odd[j]) > 1.0e10f ? odd[j] : 5;
                to = Iron_image_draw(to, &from, across, rect(odd[i], 1, size, 2), white);
                to = Iron_image_draw(to, &from, down, rect(1, odd[i], 2, size), white);
            }
        }
        whole(to);
        Iron_image_unload(from);
        Iron_image_unload(to);
    }
    Iron_image_unload(image);
}

static void image_points(void) {
    struct Iron_Color red = {255, 0, 0, 255};
    struct Iron_Image none = {0};
    /* INT_MIN over -1 was the slope of this line. */
    struct Iron_Image image = Iron_image_color(none, 8, 6, white);
    image = Iron_image_draw_line_ex(image, (struct Iron_Vector2){1, 1073741824.0f},
                                    (struct Iron_Vector2){0, -1073741824.0f}, 1, red);
    Iron_image_unload(image);
    /* Lines as raylib draws them, and one that comes from far away. */
    image = Iron_image_color(none, 8, 6, white);
    image = Iron_image_draw_line(image, 0, 0, 4, 2, red);
    pixel_is(image, 0, 0, 255, 0);
    pixel_is(image, 2, 1, 255, 0);
    pixel_is(image, 3, 1, 255, 0);
    pixel_is(image, 4, 2, 255, 255);
    image = Iron_image_draw_line(image, INT32_MIN, 5, INT32_MAX, 5, red);
    for (int32_t x = 0; x < 8; x++) pixel_is(image, x, 5, 255, 0);
    pixel_is(image, 0, 4, 255, 255);
    Iron_image_unload(image);
    image = Iron_image_color(none, 9, 9, white);
    image = Iron_image_draw_line_ex(image, (struct Iron_Vector2){0, 4}, (struct Iron_Vector2){9, 4}, 3, red);
    pixel_is(image, 4, 2, 255, 255);
    pixel_is(image, 4, 3, 255, 0);
    pixel_is(image, 4, 5, 255, 0);
    pixel_is(image, 4, 6, 255, 255);
    Iron_image_unload(image);
    image = Iron_image_color(none, 9, 9, white);
    image = Iron_image_draw_circle_lines(image, 4, 4, 4, red);
    pixel_is(image, 4, 0, 255, 0);
    pixel_is(image, 0, 4, 255, 0);
    pixel_is(image, 4, 4, 255, 255);
    image = Iron_image_draw_circle(image, 4, 4, 3, red);
    pixel_is(image, 4, 4, 255, 0);
    image = Iron_image_draw_triangle(image, (struct Iron_Vector2){-4.0e8f, -4.0e8f},
                                     (struct Iron_Vector2){-4.0e8f, 9.0e8f}, (struct Iron_Vector2){9.0e8f, -4.0e8f}, red);
    pixel_is(image, 8, 8, 255, 0);
    Iron_image_unload(image);

    image = Iron_image_color(none, 8, 6, white);
    int32_t far[] = {0, 3, -3, 40000, -40000, INT32_MAX, INT32_MIN};
    for (size_t i = 0; i < ODDS; i++) {
        for (size_t j = 0; j < ODDS; j++) {
            struct Iron_Vector2 a = {odd[i], odd[j]}, b = {odd[j], 2}, c = {3, odd[i]};
            image = Iron_image_draw_pixel_v(image, a, red);
            image = Iron_image_draw_line_v(image, a, b, red);
            for (size_t k = 0; k < sizeof(far) / sizeof(far[0]); k++) {
                image = Iron_image_draw_line_ex(image, a, c, far[k], red);
            }
            image = Iron_image_draw_circle_v(image, a, 5, red);
            image = Iron_image_draw_circle_lines_v(image, a, 5, red);
            image = Iron_image_draw_triangle(image, a, b, c, red);
            image = Iron_image_draw_triangle_ex(image, a, b, c, red, white, red);
            image = Iron_image_draw_triangle_lines(image, a, b, c, red);
        }
    }
    for (size_t i = 0; i < 7 * 7; i++) {
        int32_t a = far[i / 7], b = far[i % 7];
        image = Iron_image_draw_pixel(image, a, b, red);
        image = Iron_image_draw_line(image, a, b, b, a, red);
        image = Iron_image_draw_line(image, a, b, 2, b, red);
        image = Iron_image_draw_circle(image, a, b, 40000, red);
        image = Iron_image_draw_circle_lines(image, a, b, 40000, red);
        image = Iron_image_draw_rectangle(image, a, b, b, a, red);
    }
    whole(image);
    Iron_image_unload(image);
}

/* An operation that replaces the pixels makes the first level only: the
 * image it gives has one level, and a copy of it reads no more. */
static int pixels_set(Image image) {
    const Color *pixels = image.data;
    int set = 0;
    for (int i = 0; i < image.width * image.height; i++) set += pixels[i].r == 255;
    return set;
}

/* Circles of any radius, by the rows and columns of the image when the edge
 * has too many steps, and noise at any place (#1974). */
static void image_large_numbers(void) {
    const Color red = {255, 0, 0, 255};
    Image image = GenImageColor(16, 8, BLANK);
    int radii[] = {65537, 1 << 30, INT32_MAX};
    for (size_t i = 0; i < sizeof(radii) / sizeof(radii[0]); i++) {
        int r = radii[i];
        /* The image lies in the circle, and no part of the edge on it. */
        ImageDrawCircleLines(&image, 0, 0, r, red);
        assert(pixels_set(image) == 0);
        ImageDrawCircle(&image, 0, 0, r, red);
        assert(pixels_set(image) == 16 * 8);
        ImageClearBackground(&image, BLANK);
        /* The leftmost point of the circle is the pixel (4, 3), or (0, 3)
         * for the largest radius: the edge is a column there, and the circle is all to the right of it. */
        ImageDrawCircleLines(&image, r == INT32_MAX ? r : r + 4, 3, r, red);
        assert(pixels_set(image) == 8);
        ImageClearBackground(&image, BLANK);
        ImageDrawCircle(&image, INT32_MIN, INT32_MIN, r, red);
        ImageDrawCircle(&image, 0, 0, -r, red);
        ImageDrawCircleLines(&image, 0, 0, -r, red);
        assert(pixels_set(image) == 0);
    }
    /* Both ways of drawing give the same half plane, but for the column of
     * the edge. */
    ImageDrawCircle(&image, 65536 + 8, 4, 65536, red);
    int steps = pixels_set(image);
    ImageClearBackground(&image, BLANK);
    ImageDrawCircle(&image, 65537 + 8, 4, 65537, red);
    assert(abs(pixels_set(image) - steps) <= 8 && steps >= 7 * 8);
    UnloadImage(image);

    float scales[] = {1.0f, 1e9f, 3e38f, INFINITY, -INFINITY, NAN};
    int offsets[] = {0, INT32_MAX, INT32_MIN};
    for (size_t s = 0; s < sizeof(scales) / sizeof(scales[0]); s++) {
        for (size_t o = 0; o < 3; o++) {
            Image noise = GenImagePerlinNoise(8, 4, offsets[o], offsets[2 - o], scales[s]);
            assert(noise.data != NULL && noise.width == 8 && noise.height == 4);
            UnloadImage(noise);
        }
    }
}

static void image_levels(void) {
    struct Iron_Color red = {255, 0, 0, 255};
    Iron_List_float kernel = floats_of(9);
    kernel.items[4] = 1.0f;
    for (int32_t format = 1; format <= 13; format++) {
        for (int operation = 0; operation < 20; operation++) {
            struct Iron_Image image = Iron_image_mipmaps(numbered(20, 13, format));
            assert(image.mipmaps == 5);
            whole(image);
            struct Iron_Image mask = Iron_image_mipmaps(numbered(20, 13, 7));
            switch (operation) {
                case 0: image = Iron_image_crop(image, rect(1, 1, 9, 9)); break;
                case 1: image = Iron_image_alpha_crop(image, 0.5f); break;
                case 2: image = Iron_image_resize(image, 5, 40); break;
                case 3: image = Iron_image_resize_nn(image, 40, 5); break;
                case 4: image = Iron_image_resize_canvas(image, 30, 30, 3, 3, red); break;
                case 5: image = Iron_image_to_pot(image, red); assert(image.width == 32 && image.height == 16); break;
                case 6: image = Iron_image_rotate(image, 45); break;
                case 7: image = Iron_image_rotate_cw(image); break;
                case 8: image = Iron_image_rotate_ccw(image); break;
                case 9: image = Iron_image_flip_vertical(image); break;
                case 10: image = Iron_image_flip_horizontal(image); break;
                case 11: image = Iron_image_dither(image, 5, 6, 5, 0); break;
                case 12: image = Iron_image_alpha_mask(image, &mask); break;
                case 13: image = Iron_image_alpha_premultiply(image); break;
                case 14: image = Iron_image_blur_gaussian(image, 2); break;
                case 15: image = Iron_image_color_tint(image, red); break;
                case 16: image = Iron_image_color_contrast(image, 10); break;
                case 17: image = Iron_image_color_brightness(image, 10); break;
                case 18: image = Iron_image_color_replace(Iron_image_color_invert(image), white, red); break;
                case 19: image = Iron_image_kernel_convolution(image, kernel, 9); break;
            }
            assert(image.mipmaps == 1);
            whole(image);
            image = Iron_image_mipmaps(image);
            whole(image);
            Iron_image_unload(image);
            Iron_image_unload(mask);
        }
        /* A change of format makes the levels again. */
        struct Iron_Image image = Iron_image_format(Iron_image_mipmaps(numbered(20, 13, 7)), format);
        assert(image.mipmaps == 5 && image.format == format);
        whole(image);
        image = Iron_image_color_grayscale(image);
        assert(image.mipmaps == 5 && image.format == 1);
        whole(image);
        Iron_image_unload(image);
    }
    free(kernel.items);
    /* Levels of one pixel in one direction. */
    struct Iron_Image thin = Iron_image_mipmaps(numbered(2, 16, 7)), other = Iron_image_mipmaps(numbered(2, 16, 7));
    thin = Iron_image_draw(thin, &other, rect(0, 0, 2, 16), rect(0, 0, 2, 16), white);
    whole(thin);
    Iron_image_unload(thin);
    Iron_image_unload(other);
}

/* Formats: PNG from each, and the compressed ones, whose bytes are blocks. */
static void image_formats(const char *scratch_dir) {
    struct Iron_Image none = {0};
    struct Iron_Color red = {255, 0, 0, 255};
    Iron_String png = str(".png");
    for (int32_t format = 1; format <= 13; format++) {
        struct Iron_Image image = Iron_image_format(Iron_image_color(none, 8, 8, white), format);
        Iron_List_uint8_t file = Iron_image__export_to_memory(image, png);
        struct Iron_Image back = Iron_image__load_from_memory(png, file);
        assert(back.width == 8 && back.height == 8);
        assert(Iron_image_get_color(back, 7, 7).r >= 248);
        Iron_image_unload(back);
        free(file.items);
        int32_t unknown[] = {0, -1, 14, 24, 25, INT32_MIN, INT32_MAX};
        for (size_t i = 0; i < sizeof(unknown) / sizeof(unknown[0]); i++) {
            assert(same_image(Iron_image_format(image, unknown[i]), image));
        }
        Iron_image_unload(image);
    }

    char path[512];
    snprintf(path, sizeof(path), "%s/iron-1971.raw", scratch_dir);
    Iron_String raw_path = str(path);
    uint8_t zeros[1024] = {0};
    Iron_List_uint8_t bytes = bytes_of(zeros, sizeof(zeros));
    assert(file_of(raw_path, bytes));
    free(bytes.items);
    snprintf(path, sizeof(path), "%s/iron-1971.png", scratch_dir);
    Iron_String png_path = str(path);
    Iron_List_float kernel = floats_of(1);
    for (int32_t format = 14; format <= 24; format++) {
        /* 5 by 5 pixels are four blocks. */
        assert(Iron_color_pixel_data_size(5, 5, format) == 4 * Iron_color_pixel_data_size(4, 4, format));
        struct Iron_Image image = Iron_image__load_raw(raw_path, 5, 5, format, 0);
        assert(!image_is_empty(image));
        whole(image);
        struct Iron_Image canvas = numbered(5, 5, 7);
        assert(same_image(Iron_image_format(image, 7), image));
        assert(same_image(Iron_image_color_grayscale(image), image));
        assert(same_image(Iron_image_mipmaps(image), image));
        assert(same_image(Iron_image_crop(image, rect(1, 1, 2, 2)), image));
        assert(same_image(Iron_image_alpha_crop(image, 0.5f), image));
        assert(same_image(Iron_image_alpha_clear(image, red, 0.5f), image));
        assert(same_image(Iron_image_alpha_mask(image, &canvas), image));
        assert(same_image(Iron_image_alpha_mask(canvas, &image), canvas));
        assert(same_image(Iron_image_alpha_premultiply(image), image));
        assert(same_image(Iron_image_blur_gaussian(image, 2), image));
        assert(same_image(Iron_image_kernel_convolution(image, kernel, 1), image));
        assert(same_image(Iron_image_resize(image, 9, 9), image));
        assert(same_image(Iron_image_resize_nn(image, 9, 9), image));
        assert(same_image(Iron_image_resize_canvas(image, 9, 9, 0, 0, red), image));
        assert(same_image(Iron_image_to_pot(image, red), image));
        assert(same_image(Iron_image_dither(image, 5, 6, 5, 0), image));
        assert(same_image(Iron_image_rotate(image, 45), image));
        assert(same_image(Iron_image_rotate_cw(image), image));
        assert(same_image(Iron_image_rotate_ccw(image), image));
        assert(same_image(Iron_image_flip_vertical(image), image));
        assert(same_image(Iron_image_flip_horizontal(image), image));
        assert(same_image(Iron_image_color_tint(image, red), image));
        assert(same_image(Iron_image_color_invert(image), image));
        assert(same_image(Iron_image_color_contrast(image, 1), image));
        assert(same_image(Iron_image_color_brightness(image, 1), image));
        assert(same_image(Iron_image_color_replace(image, red, white), image));
        assert(same_image(Iron_image_clear_background(image, red), image));
        assert(same_image(Iron_image_draw_rectangle(image, 0, 0, 5, 5, red), image));
        assert(same_image(Iron_image_draw_circle(image, 2, 2, 2, red), image));
        assert(same_image(Iron_image_draw(image, &canvas, rect(0, 0, 5, 5), rect(0, 0, 5, 5), white), image));
        assert(same_image(Iron_image_draw(canvas, &image, rect(0, 0, 5, 5), rect(0, 0, 3, 3), white), canvas));
        assert(image_is_empty(Iron_image_from_rectangle(image, rect(0, 0, 4, 4))));
        assert(image_is_empty(Iron_image_from_channel(image, 0)));
        assert(Iron_image__load_colors(image).count == 0);
        assert(Iron_image__load_palette(image, 4).count == 0);
        assert(Iron_image_get_alpha_border(image, 0.5f).width == 0);
        assert(Iron_image__export_to_memory(image, png).count == 0);
        assert(!Iron_image__export(image, png_path));
        assert(Iron_image__export(image, raw_path));
        bytes = bytes_of(zeros, sizeof(zeros));
        assert(file_of(raw_path, bytes));
        free(bytes.items);
        Iron_image_unload(image);
        Iron_image_unload(canvas);
    }
    free(kernel.items);

    /* The empty image, what a load that failed gives. */
    struct Iron_Image image = numbered(4, 4, 7);
    assert(image_is_empty(Iron_image_copy(none)));
    assert(image_is_empty(Iron_image_crop(none, rect(0, 0, 1, 1))));
    assert(image_is_empty(Iron_image_mipmaps(none)));
    assert(image_is_empty(Iron_image_clear_background(none, red)));
    assert(image_is_empty(Iron_image_alpha_mask(none, &none)));
    assert(same_image(Iron_image_alpha_mask(image, &none), image));
    assert(same_image(Iron_image_draw(image, &none, rect(0, 0, 1, 1), rect(0, 0, 1, 1), red), image));
    assert(Iron_image__load_colors(none).count == 0);
    float shares[] = {-1, 2, 1.0e30f, INFINITY, -INFINITY, NAN};
    for (size_t i = 0; i < sizeof(shares) / sizeof(shares[0]); i++) {
        (void)Iron_image_get_alpha_border(image, shares[i]);
        image = Iron_image_alpha_clear(image, red, shares[i]);
    }
    Iron_image_unload(image);

    /* A size computed from the image's own that no image has. */
    struct Iron_Image wide = Iron_image_color(none, 70000, 1, white);
    int32_t turns[] = {45, -45, 135, INT32_MIN};
    for (size_t i = 0; i < 3; i++) {
        wide = Iron_image_rotate(wide, turns[i]);
        assert(wide.width == 70000 && wide.height == 1);
        whole(wide);
    }
    wide = Iron_image_rotate(wide, 90);
    assert(wide.width == 1 && wide.height == 70000);
    Iron_image_unload(wide);
    struct Iron_Image dot = Iron_image_color(none, 1, 1, white);
    for (int32_t turn = -360; turn <= 360; turn++) {
        dot = Iron_image_rotate(dot, turn);
        assert(dot.width >= 1 && dot.height >= 1);
        whole(dot);
        dot = Iron_image_crop(dot, rect(0, 0, 1, 1));
    }
    Iron_image_unload(dot);
}

/* The sizes, counts and offsets of the image functions (#1944). */
static void images(const char *scratch_dir) {
    struct Iron_Image none = {0};
    struct Iron_Color black = {0, 0, 0, 255};
    /* Sizes an image cannot have: below 1, and products that leave int
     * (46341 squared, and 65536 by 65537, which wraps to 65536). */
    int32_t bad[][2] = {
        {0, 0}, {0, 5}, {5, 0}, {-1, 1}, {1, -1}, {-2, -2}, {INT32_MIN, 1}, {1, INT32_MIN},
        {INT32_MIN, -1}, {INT32_MAX, INT32_MAX}, {46341, 46341}, {65536, 65537}, {65537, 65536},
        {23171, 23171}, {INT32_MAX, 1}, {1, INT32_MAX}, {INT32_MAX, 2},
    };
    Iron_String word = str("text");
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        int32_t w = bad[i][0], h = bad[i][1];
        assert(image_is_empty(Iron_image_color(none, w, h, white)));
        assert(image_is_empty(Iron_image_gradient_linear(none, w, h, 0, white, black)));
        assert(image_is_empty(Iron_image_gradient_radial(none, w, h, 0.5f, white, black)));
        assert(image_is_empty(Iron_image_gradient_square(none, w, h, 0.5f, white, black)));
        assert(image_is_empty(Iron_image_checked(none, w, h, 2, 2, white, black)));
        assert(image_is_empty(Iron_image_white_noise(none, w, h, 0.5f)));
        assert(image_is_empty(Iron_image_perlin_noise(none, w, h, 0, 0, 1.0f)));
        assert(image_is_empty(Iron_image_cellular(none, w, h, 4)));
        assert(image_is_empty(Iron_image_text(none, w, h, word)));
    }
    /* A divisor of 0, and the one division int cannot do. */
    int32_t divisors[] = {0, -1, -8, INT32_MIN};
    for (size_t i = 0; i < sizeof(divisors) / sizeof(divisors[0]); i++) {
        assert(image_is_empty(Iron_image_checked(none, 8, 8, divisors[i], 2, white, black)));
        assert(image_is_empty(Iron_image_checked(none, 8, 8, 2, divisors[i], white, black)));
        assert(image_is_empty(Iron_image_cellular(none, 8, 8, divisors[i])));
    }
    assert(image_is_empty(Iron_image_cellular(none, INT32_MIN, 8, -1)));
    /* What a program asks for. */
    struct Iron_Image made[] = {
        Iron_image_color(none, 8, 8, white),
        Iron_image_gradient_linear(none, 8, 8, 0, white, black),
        Iron_image_gradient_radial(none, 8, 8, 0.5f, white, black),
        Iron_image_gradient_square(none, 8, 8, 0.5f, white, black),
        Iron_image_checked(none, 8, 8, 2, 2, white, black),
        Iron_image_checked(none, 8, 8, 100, INT32_MAX, white, black),
        Iron_image_white_noise(none, 8, 8, 0.5f),
        Iron_image_perlin_noise(none, 8, 8, 100000, -100000, 1.0f),
        Iron_image_cellular(none, 8, 8, 4),
        Iron_image_cellular(none, 8, 8, INT32_MAX),
        Iron_image_text(none, 8, 8, word),
        Iron_image_color(none, 1, 1, white),
    };
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++) {
        assert(!image_is_empty(made[i]));
        Iron_image_unload(made[i]);
    }

    /* Transforms: the image comes back as it was for a size or an offset
     * that has no image. */
    struct Iron_Image image = Iron_image_checked(none, 16, 12, 4, 4, white, black);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        int32_t w = bad[i][0], h = bad[i][1];
        assert(same_image(Iron_image_resize(image, w, h), image));
        assert(same_image(Iron_image_resize_nn(image, w, h), image));
        assert(same_image(Iron_image_resize_canvas(image, w, h, 0, 0, white), image));
    }
    int32_t offsets[][2] = {
        {-16, 0}, {-100, 0}, {32, 0}, {100, 0}, {INT32_MAX, 0}, {INT32_MIN, 0},
        {0, -12}, {0, -100}, {0, 24}, {0, INT32_MAX}, {0, INT32_MIN}, {INT32_MAX, INT32_MAX},
    };
    for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        assert(same_image(Iron_image_resize_canvas(image, 32, 24, offsets[i][0], offsets[i][1], white), image));
    }
    /* Every placement that leaves a pixel on the canvas. */
    for (int32_t ox = -15; ox < 32; ox += 3) {
        for (int32_t oy = -11; oy < 24; oy += 5) {
            struct Iron_Image copy = Iron_image_copy(image);
            copy = Iron_image_resize_canvas(copy, 32, 24, ox, oy, white);
            assert(copy.width == 32 && copy.height == 24);
            Iron_image_unload(copy);
        }
    }
    /* Nearest-neighbour upscales large enough for raylib's rounding to
     * reach the row and the column after the image. */
    int32_t upscales[][2] = {{4096, 4096}, {1024, 3}, {3, 1024}, {17, 13}, {8191, 1}, {1, 8191}};
    for (size_t i = 0; i < sizeof(upscales) / sizeof(upscales[0]); i++) {
        struct Iron_Image copy = Iron_image_copy(image);
        copy = Iron_image_resize_nn(copy, upscales[i][0], upscales[i][1]);
        assert(copy.width == upscales[i][0] && copy.height == upscales[i][1]);
        Iron_image_unload(copy);
        copy = Iron_image_resize(Iron_image_copy(image), upscales[i][0] / 8 + 1, upscales[i][1] / 8 + 1);
        assert(copy.width == upscales[i][0] / 8 + 1);
        Iron_image_unload(copy);
    }
    struct Iron_Image wide = Iron_image_color(none, 40000, 1, white);
    wide = Iron_image_resize_nn(wide, 100, 1);
    assert(wide.width == 100 && wide.height == 1);
    Iron_image_unload(wide);

    /* Image.blur_gaussian: a size is held to the image, a negative one
     * does nothing. */
    int32_t blurs[] = {-1, -1000, INT32_MIN};
    for (size_t i = 0; i < sizeof(blurs) / sizeof(blurs[0]); i++) {
        assert(same_image(Iron_image_blur_gaussian(image, blurs[i]), image));
    }
    int32_t wide_blurs[] = {0, 1, 11, 12, 13, 16, 17, 100, 1000000000, INT32_MAX};
    for (size_t i = 0; i < sizeof(wide_blurs) / sizeof(wide_blurs[0]); i++) {
        struct Iron_Image copy = Iron_image_blur_gaussian(Iron_image_copy(image), wide_blurs[i]);
        assert(copy.width == 16 && copy.height == 12);
        Iron_image_unload(copy);
    }

    /* Image.load_palette: a table of at least one colour and no more than
     * the image has pixels. */
    int32_t palettes[] = {0, -1, INT32_MIN};
    for (size_t i = 0; i < sizeof(palettes) / sizeof(palettes[0]); i++) {
        assert(Iron_image__load_palette(image, palettes[i]).count == 0);
    }
    int32_t tables[] = {1, 2, 3, 192, 193, 100000000, INT32_MAX};
    for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); i++) {
        Iron_List_Iron_Color colors = Iron_image__load_palette(image, tables[i]);
        assert(colors.count == (tables[i] == 1 ? 1 : 2));
        free(colors.items);
    }
    assert(Iron_image__load_palette(none, 16).count == 0);

    /* Image.dither: the three splits of 16 bits raylib has a format for. */
    int32_t splits[][4] = {
        {4, 4, 4, 3}, {0, 0, 0, 0}, {8, 8, 0, 0}, {-1, 6, 5, 6}, {5, 6, 5, 1}, {16, 0, 0, 0},
        {INT32_MAX, 0, 0, 0}, {INT32_MIN, INT32_MIN, 0, 0}, {5, 6, 5, -16}, {100, 100, 100, 100},
    };
    for (size_t i = 0; i < sizeof(splits) / sizeof(splits[0]); i++) {
        assert(same_image(Iron_image_dither(image, splits[i][0], splits[i][1], splits[i][2], splits[i][3]), image));
    }
    int32_t known[][4] = {{5, 6, 5, 0}, {5, 5, 5, 1}, {4, 4, 4, 4}};
    for (size_t i = 0; i < 3; i++) {
        struct Iron_Image copy = Iron_image_dither(Iron_image_copy(image), known[i][0], known[i][1], known[i][2], known[i][3]);
        assert(copy.format != image.format && copy.format != 0);
        Iron_image_unload(copy);
    }

    /* A count with a list: a kernel, and the points of a fan and a strip. */
    Iron_List_float kernel = floats_of(9);
    for (int i = 0; i < 9; i++) kernel.items[i] = 1.0f / 9.0f;
    int32_t kernel_sizes[] = {10, 16, 25, 1073741824, INT32_MAX, 0, -1, -9, INT32_MIN};
    for (size_t i = 0; i < sizeof(kernel_sizes) / sizeof(kernel_sizes[0]); i++) {
        assert(same_image(Iron_image_kernel_convolution(image, kernel, kernel_sizes[i]), image));
        assert(same_image(Iron_image_kernel_convolution(image, (Iron_List_float){0}, kernel_sizes[i]), image));
    }
    int32_t square[] = {9, 4, 1};
    for (size_t i = 0; i < 3; i++) {
        struct Iron_Image copy = Iron_image_kernel_convolution(Iron_image_copy(image), kernel, square[i]);
        assert(copy.width == 16 && copy.height == 12);
        Iron_image_unload(copy);
    }
    free(kernel.items);

    Iron_List_Iron_Vector2 points = {0};
    points.items = calloc(4, sizeof(struct Iron_Vector2));
    assert(points.items != NULL);
    points.count = points.capacity = 4;
    float corners[4][2] = {{1, 1}, {1, 10}, {14, 10}, {14, 1}};
    for (int i = 0; i < 4; i++) { points.items[i].x = corners[i][0]; points.items[i].y = corners[i][1]; }
    Iron_List_Iron_Vector2 no_points = {0}, cleared = points;
    cleared.count = 0;
    int32_t point_counts[] = {INT32_MAX, 1000, 5, 4, 3, 2, 0, -1, INT32_MIN};
    struct Iron_Image canvas = Iron_image_copy(image);
    for (size_t i = 0; i < sizeof(point_counts) / sizeof(point_counts[0]); i++) {
        canvas = Iron_image_draw_triangle_fan(canvas, points, point_counts[i], white);
        canvas = Iron_image_draw_triangle_strip(canvas, points, point_counts[i], white);
        canvas = Iron_image_draw_triangle_fan(canvas, no_points, point_counts[i], white);
        canvas = Iron_image_draw_triangle_strip(canvas, no_points, point_counts[i], white);
        canvas = Iron_image_draw_triangle_fan(canvas, cleared, point_counts[i], white);
        canvas = Iron_image_draw_triangle_strip(canvas, cleared, point_counts[i], white);
    }
    Iron_image_unload(canvas);
    free(points.items);

    /* Image.load_raw: 4 by 4 pixels of 4 bytes behind a header of 8. */
    char file_name[512];
    snprintf(file_name, sizeof(file_name), "%s/iron-1944.raw", scratch_dir);
    Iron_String raw_path = str(file_name);
    uint8_t raw[72];
    for (size_t i = 0; i < sizeof(raw); i++) raw[i] = (uint8_t)i;
    Iron_List_uint8_t raw_bytes = bytes_of(raw, sizeof(raw));
    assert(file_of(raw_path, raw_bytes));
    free(raw_bytes.items);
    struct Iron_Image loaded = Iron_image__load_raw(raw_path, 4, 4, 7, 8);
    assert(loaded.width == 4 && loaded.height == 4 && ((uint8_t *)loaded._data)[0] == 8);
    Iron_image_unload(loaded);
    loaded = Iron_image__load_raw(raw_path, 4, 4, 7, 0);
    assert(loaded.width == 4 && ((uint8_t *)loaded._data)[0] == 0);
    Iron_image_unload(loaded);
    int32_t raws[][4] = {
        {-1, 1, 7, 0}, {1, -1, 7, 0}, {0, 0, 7, 0}, {INT32_MIN, INT32_MIN, 7, 0}, {65536, 65537, 7, 0},
        {46341, 46341, 1, 0}, {1000, 1000, 0, 0}, {4, 4, 99, 0}, {4, 4, -1, 0}, {4, 4, 25, 0},
        {4, 4, INT32_MIN, 0}, {4, 4, INT32_MAX, 0}, {1, 1, 7, INT32_MAX}, {4, 4, 7, -1},
        {4, 4, 7, INT32_MIN}, {4, 4, 7, INT32_MAX - 63}, {5, 5, 7, 0}, {INT32_MAX, 1, 1, 0},
    };
    for (size_t i = 0; i < sizeof(raws) / sizeof(raws[0]); i++) {
        struct Iron_Image refused = Iron_image__load_raw(raw_path, raws[i][0], raws[i][1], raws[i][2], raws[i][3]);
        if (!image_is_empty(refused)) {
            fprintf(stderr, "load_raw(%d, %d, %d, %d) gave an image\n", raws[i][0], raws[i][1], raws[i][2], raws[i][3]);
            abort();
        }
    }
    remove(file_name);
    iron_string_release(&raw_path);
    iron_string_release(&word);
    Iron_image_unload(image);
}

/* The gestures of a list are looked for, and no other (#1997). */
static void gestures(void) {
    uint32_t drag_and_tap[] = {GESTURE_DRAG, GESTURE_TAP}, drag_and_hold[] = {GESTURE_DRAG, GESTURE_HOLD};
    GestureEvent touch = {.touchAction = TOUCH_ACTION_DOWN, .pointCount = 1, .position = {{0.5f, 0.5f}}};
    ProcessGestureEvent(touch);
    Iron_gestures_set_enabled((Iron_List_Iron_Gesture){.items = (void *)drag_and_tap, .count = 2, .capacity = 2});
    assert(Iron_gestures_is_detected(GESTURE_TAP));
    Iron_gestures_set_enabled((Iron_List_Iron_Gesture){.items = (void *)drag_and_hold, .count = 2, .capacity = 2});
    assert(!Iron_gestures_is_detected(GESTURE_TAP));
    Iron_gestures_set_enabled((Iron_List_Iron_Gesture){0});
    assert(!Iron_gestures_is_detected(GESTURE_TAP));
}

static void materials(void) {
    struct Iron_Material none = {0};
    struct Iron_Texture no_texture = {0};
    /* A material without maps comes back as it was. */
    for (int32_t map = -1; map < 14; map++) {
        struct Iron_Material out = Iron_material_set_texture(none, map, &no_texture);
        assert(memcmp(&out, &none, sizeof(out)) == 0);
    }
    /* A material with raylib's table of maps, made by hand:
     * Material.default needs a window (#1786) and this test has none. */
    struct Iron_Material material = {0};
    material._maps = MemAlloc(12 * sizeof(MaterialMap));
    assert(material._maps != NULL);
    MaterialMap *maps = material._maps;
    struct Iron_Texture texture = {.id = 0, .width = 7, .height = 9, .mipmaps = 1, .format = 7};
    /* raylib's table of maps has 12 entries. */
    int32_t outside[] = {-1, 12, 13, 4096, INT32_MAX, INT32_MIN};
    for (size_t i = 0; i < sizeof(outside)/sizeof(outside[0]); i++) {
        struct Iron_Material out = Iron_material_set_texture(material, outside[i], &texture);
        assert(memcmp(&out, &material, sizeof(out)) == 0);
        for (int map = 0; map < 12; map++) assert(maps[map].texture.width != 7);
    }
    for (int32_t map = 0; map < 12; map++) {
        struct Iron_Material out = Iron_material_set_texture(material, map, &texture);
        assert(out._maps == material._maps);
        assert(maps[map].texture.width == 7 && maps[map].texture.height == 9);
    }
    Iron_material_unload(material);
}

/* Texture.update and update_rec (#1942): the pixels are a list of bytes,
 * and raylib is handed its pointer only when the list holds what the
 * upload reads. Every list here is allocated at exactly its count, so a
 * read past it is an error under AddressSanitizer. The window is raylib's
 * memory platform with the software renderer: no display is needed. */
static Iron_List_uint8_t pixel_list(int64_t count, uint8_t value) {
    Iron_List_uint8_t list = {0};
    if (count > 0) {
        list.items = malloc((size_t)count);
        assert(list.items != NULL);
        memset(list.items, value, (size_t)count);
        list.count = count;
        list.capacity = count;
    }
    return list;
}

typedef void (*texture_call)(struct Iron_Texture, struct Iron_Rectangle, Iron_List_uint8_t);

static void call_update(struct Iron_Texture tex, struct Iron_Rectangle rec, Iron_List_uint8_t pixels) {
    (void)rec;
    Iron_texture_update(tex, pixels);
}

static void call_update_rec(struct Iron_Texture tex, struct Iron_Rectangle rec, Iron_List_uint8_t pixels) {
    Iron_texture_update_rec(tex, rec, pixels);
}

/* The call stops the program (abort), and says `message` on the way. */
static void stops(texture_call call, struct Iron_Texture tex, struct Iron_Rectangle rec,
                  int64_t count, const char *message) {
    Iron_List_uint8_t pixels = pixel_list(count, 1);
    int fds[2];
    assert(pipe(fds) == 0);
    fflush(NULL);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        dup2(fds[1], 2);
        close(fds[0]);
        close(fds[1]);
        call(tex, rec, pixels);
        _exit(0);
    }
    close(fds[1]);
    char said[1024];
    size_t used = 0;
    ssize_t got;
    while (used < sizeof(said) - 1 && (got = read(fds[0], said + used, sizeof(said) - 1 - used)) > 0) used += (size_t)got;
    said[used] = 0;
    close(fds[0]);
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT || !strstr(said, message)) {
        fprintf(stderr, "expected a stop with [%s], got status %d and [%s]\n", message, status, said);
        abort();
    }
    free(pixels.items);
}

static struct Iron_Texture texture_of(int width, int height, int format) {
    /* Pixels of zeros in the format: converting an image to it is not
     * what is tested here. */
    Image image = {.width = width, .height = height, .mipmaps = 1, .format = format};
    image.data = MemAlloc((unsigned int)GetPixelDataSize(width, height, format));
    assert(image.data != NULL);
    Texture loaded = LoadTextureFromImage(image);
    UnloadImage(image);
    struct Iron_Texture tex = {0};
    memcpy(&tex, &loaded, sizeof(loaded));
    return tex;
}

static void textures(void) {
    SetTraceLogLevel(LOG_NONE);
    InitWindow(32, 32, "textures");
    assert(IsWindowReady());
    struct Iron_Rectangle none = {0};
    char message[128];

    /* Every uncompressed format the renderer loads: the exact size is
     * read and no more, one byte less stops the program. 3 x 5 pixels, so
     * that a row of 1, 2 or 3 bytes a pixel is not a multiple of 4. */
    static const int bytes_of[] = {0, 1, 2, 2, 3, 2, 2, 4, 4, 12, 16, 2, 6, 8};
    int loaded = 0;
    for (int format = 1; format <= 13; format++) {
        struct Iron_Texture tex = texture_of(3, 5, format);
        if (tex.id == 0) continue;
        loaded++;
        int64_t need = 3 * 5 * bytes_of[format];
        assert(need == GetPixelDataSize(3, 5, format));
        Iron_List_uint8_t exact = pixel_list(need, 0x40);
        Iron_texture_update(tex, exact);
        free(exact.items);
        Iron_List_uint8_t longer = pixel_list(need + 5, 0x40);
        Iron_texture_update(tex, longer);
        free(longer.items);
        snprintf(message, sizeof(message), "Texture.update needs %lld bytes of pixels, and the list has %lld",
                 (long long)need, (long long)(need - 1));
        stops(call_update, tex, none, need - 1, message);
        snprintf(message, sizeof(message), "Texture.update needs %lld bytes of pixels, and the list has 0",
                 (long long)need);
        stops(call_update, tex, none, 0, message);

        /* The rectangle's pixels: 2 x 3 at 1,2 is the bottom right corner. */
        struct Iron_Rectangle corner = {1.0f, 2.0f, 2.0f, 3.0f};
        int64_t part = 2 * 3 * bytes_of[format];
        Iron_List_uint8_t exact_part = pixel_list(part, 0x50);
        Iron_texture_update_rec(tex, corner, exact_part);
        free(exact_part.items);
        snprintf(message, sizeof(message), "Texture.update_rec needs %lld bytes of pixels, and the list has %lld",
                 (long long)part, (long long)(part - 1));
        stops(call_update_rec, tex, corner, part - 1, message);
        Iron_texture_unload(tex);
    }
    assert(loaded == 13);  /* the software renderer loads every one */

    /* What the texture holds afterwards is compared in
     * tests/raylib/window/texture_update.iron: the software renderer has
     * no way to read a texture back. */
    struct Iron_Texture tex = texture_of(4, 4, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
    assert(tex.id != 0);
    Iron_List_uint8_t whole = pixel_list(64, 7);
    Iron_texture_update(tex, whole);
    free(whole.items);
    Iron_List_uint8_t middle = pixel_list(16, 200);
    Iron_texture_update_rec(tex, (struct Iron_Rectangle){1.0f, 1.0f, 2.0f, 2.0f}, middle);
    free(middle.items);

    /* A rectangle with no pixels reads nothing, with a list of nothing. */
    Iron_List_uint8_t nothing = {0};
    Iron_texture_update_rec(tex, (struct Iron_Rectangle){4.0f, 4.0f, 0.0f, 0.0f}, nothing);
    Iron_texture_update_rec(tex, (struct Iron_Rectangle){0.0f, 0.0f, 0.9f, 4.0f}, nothing);
    Iron_texture_update_rec(tex, (struct Iron_Rectangle){0.0f, 0.0f, 4.0f, 0.0f}, nothing);

    /* A rectangle that is not inside the texture, whatever the list. */
    struct { struct Iron_Rectangle rec; const char *message; } outside[] = {
        {{3.0f, 0.0f, 2.0f, 1.0f}, "the rectangle 3,0 2x1 is not inside the texture (4x4)"},
        {{0.0f, 4.0f, 1.0f, 1.0f}, "the rectangle 0,4 1x1 is not inside the texture (4x4)"},
        {{-1.0f, 0.0f, 2.0f, 2.0f}, "the rectangle -1,0 2x2 is not inside the texture (4x4)"},
        {{0.0f, -1.0f, 2.0f, 2.0f}, "the rectangle 0,-1 2x2 is not inside the texture (4x4)"},
        {{2.0f, 2.0f, -1.0f, 1.0f}, "the rectangle 2,2 -1x1 is not inside the texture (4x4)"},
        {{2.0f, 2.0f, 1.0f, -1.0f}, "the rectangle 2,2 1x-1 is not inside the texture (4x4)"},
        {{0.0f, 0.0f, 5.0f, 5.0f}, "the rectangle 0,0 5x5 is not inside the texture (4x4)"},
        {{2147483520.0f, 0.0f, 2147483520.0f, 1.0f}, "is not inside the texture (4x4)"},
        {{NAN, 0.0f, 1.0f, 1.0f}, "a coordinate that is not a number or is out of range"},
        {{0.0f, 0.0f, 1.0f, NAN}, "a coordinate that is not a number or is out of range"},
        {{0.0f, INFINITY, 1.0f, 1.0f}, "a coordinate that is not a number or is out of range"},
        {{0.0f, 0.0f, -INFINITY, 1.0f}, "a coordinate that is not a number or is out of range"},
        {{0.0f, 0.0f, 3.0e9f, 1.0f}, "a coordinate that is not a number or is out of range"},
        {{-3.0e9f, 0.0f, 1.0f, 1.0f}, "a coordinate that is not a number or is out of range"},
        {{0.0f, 0.0f, 2147483648.0f, 1.0f}, "a coordinate that is not a number or is out of range"},
    };
    for (size_t i = 0; i < sizeof(outside) / sizeof(outside[0]); i++)
        stops(call_update_rec, tex, outside[i].rec, 64, outside[i].message);

    /* A texture value a program wrote itself: its fields are public. The
     * size it claims is the size the list must have, so the largest
     * claim stops the program and does not wrap round to a small number. */
    struct Iron_Texture claimed = tex;
    claimed.width = INT32_MAX;
    claimed.height = INT32_MAX;
    stops(call_update, claimed, none, 64, "Texture.update needs 9223372036854775807 bytes");
    claimed.format = PIXELFORMAT_UNCOMPRESSED_R32G32B32A32;
    stops(call_update, claimed, none, 64, "Texture.update needs 9223372036854775807 bytes");
    claimed.format = PIXELFORMAT_UNCOMPRESSED_GRAYSCALE;
    stops(call_update, claimed, none, 64, "Texture.update needs 4611686014132420609 bytes");
    claimed = tex;
    claimed.width = 5;
    stops(call_update, claimed, none, 64, "Texture.update needs 80 bytes of pixels, and the list has 64");
    /* No pixels to upload, and formats raylib does not update (compressed
     * ones and numbers that are no format): nothing is read. */
    int32_t sizes[][2] = {{0, 4}, {4, 0}, {-4, 4}, {4, -4}, {INT32_MIN, INT32_MIN}, {INT32_MIN, 4}};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        claimed = tex;
        claimed.width = sizes[i][0];
        claimed.height = sizes[i][1];
        Iron_texture_update(claimed, nothing);
    }
    int32_t formats[] = {0, -1, 14, 15, 24, 25, 99, INT32_MIN, INT32_MAX};
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        claimed = tex;
        claimed.format = formats[i];
        Iron_texture_update(claimed, nothing);
        Iron_texture_update_rec(claimed, (struct Iron_Rectangle){0.0f, 0.0f, 4.0f, 4.0f}, nothing);
    }
    Iron_texture_unload(tex);
    CloseWindow();
    /* Without a window the call is stopped before the list is looked at. */
    stops(call_update, tex, none, 64, "Texture.update needs a window, and none is open");
    stops(call_update_rec, tex, none, 64, "Texture.update_rec needs a window, and none is open");
}

/* Resources used after they were freed (#3118). */
#define STOPS(statement, want) do { \
        int fd_ = start_child(); \
        if (fd_ < 0) { statement; _exit(0); } \
        expect_stop(fd_, "iron: " want " that was freed", __LINE__); \
    } while (0)

static void freed_images(void) {
    struct Iron_Image none = {0};
    struct Iron_Color red = {255, 0, 0, 255};
    struct Iron_Image img = Iron_image_color(none, 8, 8, red);
    struct Iron_Image other = Iron_image_color(none, 8, 8, red);
    /* Drawn on in place: the value it was called on is still good. */
    struct Iron_Image drawn = Iron_image_draw_pixel(img, 1, 1, red);
    assert(drawn._held == img._held && Iron_image_is_valid(img));
    drawn = Iron_image_draw(img, &img, (struct Iron_Rectangle){0, 0, 8, 8}, (struct Iron_Rectangle){0, 0, 8, 8}, red);
    assert(drawn._held == img._held);
    /* A changed image takes the place of the old one. */
    REFUSES(Iron_image_get_color(img, 8, 0), "Image.get_color with x outside 0 to 7\n  x: 8\n");
    REFUSES(Iron_image_get_color(img, 0, -1), "Image.get_color with y outside 0 to 7\n  y: -1\n");
    struct Iron_Image same = Iron_image_resize_nn(img, 0, 4);  /* refused: as it was */
    assert(same._held == img._held && Iron_image_is_valid(img));
    struct Iron_Image small = Iron_image_resize_nn(img, 4, 4);
    assert(!Iron_image_is_valid(img) && Iron_image_is_valid(small));
    STOPS(Iron_image_copy(img), "Image.copy uses an Image");
    STOPS(Iron_image_unload(img), "Image.unload uses an Image");
    STOPS(Iron_image_resize_nn(img, 0, 4), "Image.resize_nn uses an Image");
    STOPS(Iron_image_draw_pixel(img, 1, 1, red), "Image.draw_pixel uses an Image");
    STOPS(Iron_image_draw(other, &img, (struct Iron_Rectangle){0, 0, 1, 1}, (struct Iron_Rectangle){0, 0, 1, 1}, red),
          "Image.draw uses an Image");
    STOPS(Iron_image_alpha_mask(other, &img), "Image.alpha_mask uses an Image");
    STOPS(Iron_image__load_colors(img), "Image.load_colors uses an Image");
    Iron_String path = str("/dev/null");
    STOPS(Iron_image__export_as_code(img, path), "Image.export_as_code uses an Image");
    /* Its own mask, as raylib allows. */
    struct Iron_Image masked = Iron_image_alpha_mask(other, &other);
    assert(Iron_image_is_valid(masked) && !Iron_image_is_valid(other));
    Iron_image_unload(masked);
    Iron_image_unload(small);
    /* The allocator gives the same address to the next image of the size. */
    struct Iron_Image first = Iron_image_color(none, 8, 8, red);
    for (int i = 0; i < 100; i++) {
        struct Iron_Image next = Iron_image_color(none, 8, 8, red);
        assert(next._held != first._held);
        Iron_image_unload(first);
        STOPS(Iron_image_copy(first), "Image.copy uses an Image");
        first = next;
        if (i > 4) i += 20;
    }
    Iron_image_unload(first);
    /* What owns nothing is never freed. */
    Iron_image_unload(none);
    Iron_image_unload(none);

    /* The table grows, and gives its entries back in any order. */
    enum { many = 1000 };
    static struct Iron_Image all[many];
    for (int i = 0; i < many; i++) all[i] = Iron_image_color(none, 1, 1, red);
    for (int step = 0; step < 3; step++) {
        for (int i = step; i < many; i += 3) Iron_image_unload(all[i]);
        for (int i = 0; i < many; i++) assert(Iron_image_is_valid(all[i]) == (i % 3 > step));
    }
    iron_string_release(&path);
}

static void freed_sounds(const char *wav_path) {
    Iron_String path = str(wav_path), code = str("/dev/null");
    struct Iron_Wave wave = Iron_wave__load(path);
    struct Iron_Wave copy = Iron_wave_copy(wave);
    REFUSES(Iron_wave_crop(wave, -1, 10), "Wave.crop with initFrame outside 0 to ");
    REFUSES(Iron_wave_crop(wave, 10, 10), "Wave.crop with finalFrame outside 11 to ");
    REFUSES(Iron_wave_crop(wave, 0, INT32_MAX), "Wave.crop with finalFrame outside 1 to ");
    struct Iron_Wave part = Iron_wave_crop(wave, 0, 10);
    assert(Iron_wave_is_valid(copy) && !Iron_wave_is_valid(wave));
    STOPS(Iron_wave_copy(wave), "Wave.copy uses a Wave");
    STOPS(Iron_wave_format(wave, 8000, 8, 1), "Wave.format uses a Wave");
    STOPS(Iron_wave_load_samples(wave), "Wave.load_samples uses a Wave");
    STOPS(Iron_wave__export_as_code(wave, code), "Wave.export_as_code uses a Wave");
    STOPS(Iron_wave__to_sound(wave), "Wave.to_sound uses a Wave");
    STOPS(Iron_wave_unload(wave), "Wave.unload uses a Wave");
    Iron_wave_unload(part);

    Iron_audio__init();
    struct Iron_Sound sound = Iron_sound__from_wave(&copy);
    Iron_wave_unload(copy);
    STOPS(Iron_sound__from_wave(&copy), "Sound.from_wave uses a Wave");
    assert(Iron_sound_is_valid(sound));
    struct Iron_AudioStream inside = sound.stream;
    Iron_audiostream_set_volume(inside, 0.5f);
    assert(Iron_sound__play(sound));
    Iron_sound_unload(sound);
    assert(!Iron_sound_is_valid(sound));
    STOPS(Iron_sound__play(sound), "Sound.play uses a Sound");
    STOPS(Iron_sound_stop(sound), "Sound.stop uses a Sound");
    STOPS(Iron_sound_is_playing(sound), "Sound.is_playing uses a Sound");
    STOPS(Iron_sound__alias(sound), "Sound.alias uses a Sound");
    STOPS(Iron_sound_unload(sound), "Sound.unload uses a Sound");
    STOPS(Iron_audiostream_set_volume(inside, 0.5f), "AudioStream.set_volume uses an AudioStream");

    /* A sound's stream unloaded on its own ends the sound, and what plays. */
    struct Iron_Sound playing = Iron_sound__load(path);
    assert(Iron_sound__play(playing));
    assert(Iron_audio_active_slot_count() == 1);
    Iron_audiostream_unload(playing.stream);
    assert(Iron_audio_active_slot_count() == 0);
    Iron_audio_detach_all();
    STOPS(Iron_sound_unload(playing), "Sound.unload uses a Sound");

    struct Iron_Music music = Iron_music__load(path);
    assert(Iron_music_is_valid(music));
    struct Iron_Music looping = Iron_music_set_looping(music, true);
    Iron_music_update(music);   /* one stream under both values */
    Iron_music_update(looping);
    Iron_music_unload(looping);
    assert(!Iron_music_is_valid(music));
    STOPS(Iron_music_update(music), "Music.update uses a Music");
    STOPS(Iron_music__play(looping), "Music.play uses a Music");
    STOPS(Iron_music_seek(music, 0.0f), "Music.seek uses a Music");
    STOPS(Iron_music_unload(music), "Music.unload uses a Music");

    struct Iron_AudioStream stream = Iron_audiostream__load(8000, 32, 1);
    assert(Iron_audiostream_is_valid(stream));
    Iron_audiostream_unload(stream);
    STOPS(Iron_audiostream_play(stream), "AudioStream.play uses an AudioStream");
    STOPS(Iron_audiostream_attach_processor(stream, (Iron_Closure){.fn = no_callback}),
          "AudioStream.attach_processor uses an AudioStream");
    STOPS(Iron_audiostream_unload(stream), "AudioStream.unload uses an AudioStream");
    Iron_audio_close();
    iron_string_release(&path);
    iron_string_release(&code);
}

/* What lies under a sound or a music is freed with the last of them (#1973). */

/* The level of the last buffer the mixer gave the null device that was one
 * level from end to end, and not silence. */
static _Atomic float heard;

static void listen(void *env, void *buffer, unsigned frames) {
    (void)env;
    const float *samples = buffer;
    float first = samples[0], last = samples[frames * 2 - 1];
    if (first != 0.0f && first == last) atomic_store(&heard, first);
}

/* Paces a loop that polls: nothing is decided by how long it takes. */
static void pause_ms(void) { nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL); }

/* Plays the sound until the mixer gives `want` (0: any level), and stops it.
 * The bound is for a level that never comes. */
static float play_until(struct Iron_Sound sound, float want) {
    atomic_store(&heard, 0.0f);
    float now = 0.0f;
    for (int i = 0; i < 10000 && (now == 0.0f || (want != 0.0f && fabsf(now - want) > 0.001f)); i++) {
        if (!Iron_sound_is_playing(sound)) {
            Iron_sound_stop(sound);  /* gives the slot of a play that ended back */
            assert(Iron_sound__play(sound));
        }
        pause_ms();
        now = atomic_load(&heard);
    }
    Iron_sound_stop(sound);
    return now;
}

static void unload_by(struct Iron_Sound sound, int way) {
    if (way == 0) Iron_sound_unload(sound);
    else if (way == 1) Iron_sound_unload_alias(sound);
    else Iron_audiostream_unload(sound.stream);
}

/* A sound, an alias and an alias of the alias, unloaded in every order and
 * by every call: the ones that are left play the samples as they were. */
static void shared_samples(void) {
    enum { length = 8000 };
    static float level[length];
    for (int i = 0; i < length; i++) level[i] = 0.5f;
    struct Iron_Wave wave = {.frameCount = length, .sampleRate = 8000, .sampleSize = 32, .channels = 1, ._data = level};
    Iron_audio__init();
    void (*fn)(void *, void *, unsigned) = listen;
    Iron_Closure hear = {0};
    memcpy(&hear.fn, &fn, sizeof(fn));
    Iron_audio_attach_mixed_processor(hear);
    struct Iron_Sound alone = Iron_sound__from_wave(&wave);
    float want = play_until(alone, 0.0f);
    assert(want > 0.1f && want < 1.0f);
    size_t size = (size_t)alone.frameCount * 2 * sizeof(float);
    Iron_sound_unload(alone);

    static const int orders[6][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    for (int order = 0; order < 6; order++) {
        for (int way = 0; way < 6; way++) {
            struct Iron_Sound all[3];
            all[0] = Iron_sound__from_wave(&wave);
            all[1] = Iron_sound__alias(all[0]);
            all[2] = Iron_sound__alias(all[1]);
            for (int step = 0; step < 3; step++) {
                struct Iron_Sound gone = all[orders[order][step]];
                unload_by(gone, way < 3 ? way : (way + step) % 3);
                assert(!Iron_sound_is_valid(gone));
                /* Takes the place of the samples if they were freed. */
                void *other = malloc(size);
                memset(other, 0xc1, size);
                if (step < 2) {
                    struct Iron_Sound left = all[orders[order][2]];
                    assert(Iron_sound_is_valid(left));
                    assert(fabsf(play_until(left, want) - want) <= 0.001f);
                }
                free(other);
            }
            STOPS(Iron_sound__play(all[order % 3]), "Sound.play uses a Sound");
            STOPS(Iron_sound__alias(all[0]), "Sound.alias uses a Sound");
            STOPS(Iron_sound_unload_alias(all[1]), "Sound.unload_alias uses a Sound");
        }
    }
    /* An alias made after the sound it came from has lost another. */
    struct Iron_Sound first = Iron_sound__from_wave(&wave);
    for (int i = 0; i < 20; i++) {
        struct Iron_Sound next = Iron_sound__alias(first);
        Iron_sound_unload(first);
        first = next;
    }
    assert(fabsf(play_until(first, want) - want) <= 0.001f);
    Iron_sound_unload_alias(first);
    Iron_audio_detach_mixed_processor();
    Iron_audio_close();
}

static void *unload_all(void *arg) {
    struct Iron_Sound *sounds = arg;
    for (int i = 0; i < 100; i++) Iron_sound_unload(sounds[i]);
    return NULL;
}

/* A source and its aliases unloaded by several threads while all play. */
static void shared_samples_in_threads(void) {
    enum { threads = 3, rounds = 100 };
    static struct Iron_Sound sounds[threads][rounds];
    static float level[512];
    struct Iron_Wave wave = {.frameCount = 512, .sampleRate = 8000, .sampleSize = 32, .channels = 1, ._data = level};
    Iron_audio__init();
    for (int i = 0; i < rounds; i++) {
        sounds[0][i] = Iron_sound__from_wave(&wave);
        for (int t = 1; t < threads; t++) sounds[t][i] = Iron_sound__alias(sounds[0][i]);
        for (int t = 0; t < threads && i < 5; t++) Iron_sound__play(sounds[t][i]);
    }
    pthread_t ids[threads];
    for (int t = 0; t < threads; t++) assert(pthread_create(&ids[t], NULL, unload_all, sounds[t]) == 0);
    for (int t = 0; t < threads; t++) assert(pthread_join(ids[t], NULL) == 0);
    assert(Iron_audio_active_slot_count() == 0);
    Iron_audio_close();
}

/* A music loaded from memory reads nothing of the list once it is loaded:
 * the list lies in pages that cannot be read after that. */
static void music_owns_file(const char *wav_path, const char *scratch_dir) {
    char ogg[4096], qoa[4096];
    snprintf(ogg, sizeof(ogg), "%s", wav_path);
    char *name = strrchr(ogg, '/');
    name = name ? name + 1 : ogg;
    snprintf(name, sizeof(ogg) - (size_t)(name - ogg), "loop.ogg");
    snprintf(qoa, sizeof(qoa), "%s/music_owns_file.qoa", scratch_dir);
    Iron_String wav_name = str(wav_path), qoa_name = str(qoa);
    struct Iron_Wave wave = Iron_wave_format(Iron_wave__load(wav_name), 8000, 16, 1);
    assert(Iron_wave__export(wave, qoa_name));
    Iron_wave_unload(wave);
    iron_string_release(&wav_name);
    iron_string_release(&qoa_name);

    Iron_audio__init();
    const char *files[][2] = {{wav_path, ".wav"}, {ogg, ".ogg"}, {qoa, ".qoa"}};
    for (int f = 0; f < 3; f++) {
        for (int by_stream = 0; by_stream < 2; by_stream++) {
            Iron_String path = str(files[f][0]), type = str(files[f][1]);
            Iron_List_uint8_t file = file_bytes(iron_string_cstr(&path));
            assert(file.count > 0);
            void *pages = mmap(NULL, (size_t)file.count, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            assert(pages != MAP_FAILED);
            memcpy(pages, file.items, (size_t)file.count);
            Iron_List_uint8_t list = {.items = pages, .count = file.count, .capacity = file.count};
            struct Iron_Music music = Iron_music__load_from_memory(type, list);
            assert(mprotect(pages, (size_t)file.count, PROT_NONE) == 0);
            assert(Iron_music_is_valid(music));
            assert(Iron_music__play(music));
            /* To its end and past it: the last bytes are read, and the first again. */
            float most = 0.0f, now = 0.0f;
            for (int i = 0; i < 30000 && now + 0.02f >= most; i++) {
                Iron_music_update(music);
                pause_ms();
                now = Iron_music_get_time_played(music);
                if (now > most) most = now;
            }
            assert(now + 0.02f < most);
            Iron_music_seek(music, 0.01f);
            Iron_music_update(music);
            struct Iron_Music looping = Iron_music_set_looping(music, false);
            Iron_music_stop(looping);
            Iron_music__play(looping);
            Iron_music_update(looping);
            if (by_stream) Iron_audiostream_unload(looping.stream);
            else Iron_music_unload(looping);
            STOPS(Iron_music_update(music), "Music.update uses a Music");
            munmap(pages, (size_t)file.count);
            free(file.items);
            iron_string_release(&path);
            iron_string_release(&type);
        }
    }
    Iron_audio_close();
    remove(qoa);
}

/* The repository has no animated model: one bone that moves, in glTF. */
static void freed_animations(const char *scratch_dir) {
    static const char model[] =
        "{\"asset\":{\"version\":\"2.0\"},\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"name\":\"body\",\"c"
        "hildren\":[1]},{\"name\":\"bone\"}],\"skins\":[{\"joints\":[1]}],\"buffers\":[{\"byteLength\":32,\"uri"
        "\":\"data:application/octet-stream;base64,AAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAQAAAQEA=\"}],"
        "\"bufferViews\":[{\"buffer\":0,\"byteOffset\":0,\"byteLength\":8},{\"buffer\":0,\"byteOffset\":8,\"by"
        "teLength\":24}],\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":2,\"type\":\"SCALA"
        "R\",\"min\":[0],\"max\":[1]},{\"bufferView\":1,\"componentType\":5126,\"count\":2,\"type\":\"VEC3\"}],\""
        "animations\":[{\"name\":\"move\",\"samplers\":[{\"input\":0,\"output\":1,\"interpolation\":\"LINEAR\"}]"
        ",\"channels\":[{\"sampler\":0,\"target\":{\"node\":1,\"path\":\"translation\"}}]}]}";
    char file[1024];
    snprintf(file, sizeof(file), "%s/one_bone.gltf", scratch_dir);
    FILE *f = fopen(file, "w");
    assert(f != NULL && fputs(model, f) >= 0 && fclose(f) == 0);
    struct Iron_ModelAnimation none = {0};
    struct Iron_Model no_model = {0};
    Iron_String path = str(file);
    Iron_List_Iron_ModelAnimation anims = Iron_modelanimation__load(path);
    assert(anims.count == 1 && anims.items[0].keyframeCount > 0);
    (void)Iron_model_animation_valid(no_model, &anims.items[0]);
    Iron_modelanimation_unload_all(none, anims);
    STOPS(Iron_model_animation_valid(no_model, &anims.items[0]), "Model.animation_valid uses a ModelAnimation");
    STOPS(Iron_modelanimation_unload(anims.items[0]), "ModelAnimation.unload uses a ModelAnimation");
    STOPS(Iron_modelanimation_unload_all(none, anims), "ModelAnimation.unload_all uses a ModelAnimation");
    free(anims.items);
    remove(file);
    iron_string_release(&path);
}

static void freed_in_window(void) {
    struct Iron_Image no_image = {0};
    struct Iron_Font no_font = {0};
    struct Iron_Mesh no_mesh = {0};
    struct Iron_Model no_model = {0};
    struct Iron_Material no_material = {0};
    struct Iron_Color white = {255, 255, 255, 255};
    struct Iron_Vector3 origin = {0, 0, 0};
    struct Iron_Matrix unit = Iron_matrix_identity();
    Iron_String text = str("abc"), title = str("t"), empty = str("");
    Iron_window__init(64, 64, title);
    assert(Iron_window_is_ready());
    struct Iron_Image img = Iron_image_color(no_image, 8, 8, white);

    /* A texture, and the next one, which OpenGL gives the same name. */
    struct Iron_Texture tex = Iron_image__to_texture(img);
    struct Iron_Texture mip = Iron_texture_gen_mipmaps(tex);
    assert(mip._held == tex._held);
    Iron_texture_draw(tex, 0, 0, white);
    Iron_texture_unload(tex);
    struct Iron_Texture next = Iron_image__to_texture(img);
    assert(next._held != tex._held && Iron_texture_is_valid(next) && !Iron_texture_is_valid(tex));
    STOPS(Iron_texture_draw(tex, 0, 0, white), "Texture.draw uses a Texture");
    STOPS(Iron_texture_draw(mip, 0, 0, white), "Texture.draw uses a Texture");
    STOPS(Iron_image__from_texture(&tex), "Image.from_texture uses a Texture");
    STOPS(Iron_texture_unload(tex), "Texture.unload uses a Texture");

    struct Iron_RenderTexture target = Iron_rendertexture__load(16, 16);
    Iron_draw_begin_texture_mode(&target);
    Iron_draw_end_texture_mode();
    Iron_texture_draw(target.texture, 0, 0, white);
    Iron_rendertexture_unload(target);
    STOPS(Iron_draw_begin_texture_mode(&target), "Draw.begin_texture_mode uses a RenderTexture");
    STOPS(Iron_texture_draw(target.texture, 0, 0, white), "Texture.draw uses a Texture");
    STOPS(Iron_rendertexture_unload(target), "RenderTexture.unload uses a RenderTexture");

    /* The default font may be asked for in every frame, and unloading it
     * does nothing, as in raylib. */
    struct Iron_Font standard = Iron_font_default(no_font);
    assert(standard.texture._held != 0 && standard.texture._held == Iron_font_default(no_font).texture._held);
    Iron_font_unload(standard);
    Iron_font_unload(standard);
    assert(Iron_font_measure_ex(standard, text, 10, 1).x > 0);
    struct Iron_GlyphInfo glyph = Iron_font__get_glyph_info(standard, 'a');
    assert(found_it() && glyph.value == 'a');
    assert(Iron_image_is_valid(glyph.image));
    Iron_image_unload(glyph.image);
    STOPS(Iron_image_copy(glyph.image), "Image.copy uses an Image");

    /* A font out of an image: letters 2 pixels wide between key pixels. */
    struct Iron_Color key = {255, 0, 255, 255};
    struct Iron_Image letters = Iron_image_color(no_image, 13, 6, key);
    for (int i = 0; i < 4; i++) letters = Iron_image_draw_rectangle(letters, 1 + 3 * i, 1, 2, 4, white);
    struct Iron_Font font = Iron_font__from_image(&letters, key, 'a');
    assert(font.glyphCount == 4 && font.texture._held != standard.texture._held);
    assert(Iron_font_measure_ex(font, text, 10, 1).x > 0);
    Iron_font_unload(font);

    /* What cannot be read as a font is not the default font: the program
     * could not tell that its own did not load (#1924). */
    assert(Iron_font_is_valid(standard));
    static uint8_t zeros[4096];
    FILE *file = fopen("raylib_shims_zeros.ttf", "wb");
    assert(file && fwrite(zeros, 1, sizeof(zeros), file) == sizeof(zeros) && fclose(file) == 0);
    Iron_List_uint8_t bytes = {.items = zeros, .count = sizeof(zeros), .capacity = sizeof(zeros)};
    Iron_List_int32_t no_points = {0};
    Iron_String zeros_ttf = iron_string_from_cstr("raylib_shims_zeros.ttf", 22);
    Iron_String missing_png = iron_string_from_cstr("raylib_shims_missing.png", 24);
    Iron_String ttf = iron_string_from_cstr(".ttf", 4), other = iron_string_from_cstr(".txt", 4);
    struct Iron_Image plain = Iron_image_color(no_image, 4, 4, white);
    struct Iron_Font unread[] = {
        Iron_font__load(zeros_ttf),
        Iron_font__load(missing_png),
        Iron_font__load_ex(zeros_ttf, 20, no_points),
        Iron_font__from_memory(ttf, bytes, 20, no_points),
        Iron_font__from_memory(other, bytes, 20, no_points),
        Iron_font__from_memory(ttf, bytes, 20, no_points),
        Iron_font__from_image(&plain, key, 'a'),
    };
    for (size_t i = 0; i < sizeof(unread) / sizeof(unread[0]); i++) {
        assert(!Iron_font_is_valid(unread[i]));
        assert(unread[i].baseSize == 0 && unread[i].glyphCount == 0 && unread[i].texture.id == 0);
        assert(Iron_font_measure_ex(unread[i], text, 10, 1).x >= 0);
        Iron_font_unload(unread[i]);
    }
    Iron_image_unload(plain);
    iron_string_release(&missing_png);
    remove("raylib_shims_zeros.ttf");
    STOPS(Iron_font_measure_ex(font, text, 10, 1), "Font.measure_ex uses a Font");
    int32_t capital = 'A';
    Iron_List_int32_t capitals = {.items = &capital, .count = 1};
    STOPS(Iron_font_measure_codepoints(font, capitals, 10, 1), "Font.measure_codepoints uses a Font");
    STOPS(Iron_font_draw_ex(font, text, (struct Iron_Vector2){0, 0}, 10, 1, white), "Font.draw_ex uses a Font");
    STOPS(Iron_font__get_glyph_info(font, 'a'), "Font.get_glyph_info uses a Font");
    STOPS(Iron_image_text_ex(no_image, &font, text, 10, 1, white), "Image.text_ex uses a Font");
    STOPS(Iron_texture_draw(font.texture, 0, 0, white), "Texture.draw uses a Texture");
    STOPS(Iron_font_unload(font), "Font.unload uses a Font");

    /* A mesh: uploading changes it in place, new tangents replace the old. */
    struct Iron_Mesh cube = Iron_mesh_cube(no_mesh, 1, 1, 1);
    struct Iron_Mesh with = Iron_mesh_gen_tangents(cube);
    assert(with._held == cube._held && with._tangents);
    struct Iron_Mesh again = Iron_mesh_gen_tangents(with);
    assert(again._held != with._held);
    STOPS(Iron_mesh_bounding_box(with), "Mesh.bounding_box uses a Mesh");
    STOPS(Iron_mesh_unload(cube), "Mesh.unload uses a Mesh");
    struct Iron_Material material = Iron_material_default(no_material);
    Iron_mesh_draw(again, &material, unit);

    /* Its model owns it. */
    struct Iron_Model model = Iron_model_from_mesh(no_model, &again);
    Iron_mesh_draw(again, &material, unit);
    Iron_model_draw(Iron_model_set_mesh_material(model, 0, 0), origin, 1, white);
    Iron_model_unload(model);
    assert(!Iron_model_is_valid(model));
    STOPS(Iron_model_draw(model, origin, 1, white), "Model.draw uses a Model");
    STOPS(Iron_model_bounding_box(model), "Model.bounding_box uses a Model");
    STOPS(Iron_model_unload(model), "Model.unload uses a Model");
    STOPS(Iron_mesh_draw(again, &material, unit), "Mesh.draw uses a Mesh");
    struct Iron_Mesh poly = Iron_mesh_poly(no_mesh, 5, 1);
    struct Iron_Model early = Iron_model_from_mesh(no_model, &poly);
    Iron_mesh_unload(poly);
    STOPS(Iron_model_draw(early, origin, 1, white), "Model.draw uses a Model");
    STOPS(Iron_model_unload(early), "Model.unload uses a Model");

    /* A material and the textures it was given. */
    material = Iron_material_set_texture(material, 0, &next);
    material = Iron_material_set_texture(material, 1, &next);
    Iron_texture_draw(next, 0, 0, white);
    struct Iron_Texture second = Iron_image__to_texture(img);
    struct Iron_Material changed = Iron_material_set_texture(material, 0, &second);
    assert(changed._held == material._held);
    assert(Iron_texture_is_valid(next));      /* map 1 has it still */
    struct Iron_Texture third = Iron_image__to_texture(img);
    material = Iron_material_set_texture(material, 1, &third);
    assert(!Iron_texture_is_valid(next));     /* the last map gave it up */
    struct Iron_Mesh plane = Iron_mesh_plane(no_mesh, 1, 1, 1, 1);
    Iron_mesh_draw(plane, &material, unit);
    struct Iron_Material shares = Iron_material_default(no_material);
    shares = Iron_material_set_texture(shares, 0, &third);
    Iron_material_unload(material);
    assert(!Iron_texture_is_valid(second) && !Iron_texture_is_valid(third));
    STOPS(Iron_mesh_draw(plane, &material, unit), "Mesh.draw uses a Material");
    STOPS(Iron_material_set_texture(material, 0, &third), "Material.set_texture uses a Material");
    STOPS(Iron_material_unload(material), "Material.unload uses a Material");
    STOPS(Iron_mesh_draw(plane, &shares, unit), "Mesh.draw uses a Texture");
    /* The name of `third` is another's by now, and stays with it. */
    struct Iron_Texture reuses = Iron_image__to_texture(img);
    Iron_material_unload(shares);
    struct Iron_Image pixels = Iron_image__from_texture(&reuses);
    assert(pixels.width == 8 && Iron_image_is_valid(pixels));
    Iron_image_unload(pixels);
    /* A map the material does not have: the texture is released. */
    struct Iron_Material last = Iron_material_default(no_material);
    last = Iron_material_set_texture(last, 12, &reuses);
    assert(!Iron_texture_is_valid(reuses));
    Iron_material_unload(last);

    /* The software renderer has no shaders: the default one is what a load
     * with no source gives. It is raylib's. */
    struct Iron_Shader shader = Iron_shader__load_from_memory(empty, empty);
    Iron_shader_unload(shader);
    (void)Iron_shader_is_valid(shader);
    Iron_mesh_unload(plane);
    Iron_image_unload(img);
    Iron_image_unload(letters);
    Iron_window_close();
    /* raylib frees its default font with the window. */
    STOPS(Iron_font_measure_ex(standard, text, 10, 1), "Font.measure_ex uses a Font");
    iron_string_release(&text);
    iron_string_release(&title);
    iron_string_release(&empty);
}

/* One thread copies an image while another unloads it. The unload waits for
 * a copy at work, and a copy that comes after it stops the program: never a
 * read of freed pixels, which AddressSanitizer would report. */
static atomic_int copies;

static void *copy_until_gone(void *arg) {
    const struct Iron_Image *img = arg;
    while (Iron_image_is_valid(*img)) {
        Iron_image_unload(Iron_image_copy(*img));
        atomic_fetch_add(&copies, 1);
    }
    return NULL;
}

static void freed_in_a_thread(void) {
    for (int round = 0; round < 20; round++) {
        fflush(NULL);
        pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            freopen("/dev/null", "w", stderr);
            struct Iron_Image img = Iron_image_color((struct Iron_Image){0}, 512, 512, (struct Iron_Color){1, 2, 3, 4});
            pthread_t reader;
            assert(pthread_create(&reader, NULL, copy_until_gone, &img) == 0);
            while (atomic_load(&copies) < round) sched_yield();
            Iron_image_unload(img);
            assert(pthread_join(reader, NULL) == 0);
            _exit(0);
        }
        int status;
        assert(waitpid(child, &status, 0) == child);
        assert((WIFEXITED(status) && WEXITSTATUS(status) == 0) ||
               (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT));
    }
}

/* test_raylib_shims WAV DIR [GROUP]: every group, or the one named. */
int main(int argc, char **argv) {
    assert(argc == 3 || argc == 4);  /* a WAV file, and a directory to write in */
    const char *only = argc == 4 ? argv[3] : NULL;
#define GROUP(name, call) do { if (!only || strcmp(only, name) == 0) { call; } } while (0)
    /* Hundreds of children end with abort(): none of them writes a core. */
    setrlimit(RLIMIT_CORE, &(struct rlimit){0, 0});
    iron_runtime_init(0, NULL);  /* the table of interned strings */
    GROUP("formats", formats());
    GROUP("bad_formats", bad_formats());
    GROUP("strings", strings());
    GROUP("dropped_paths", dropped_paths());
    GROUP("materials", materials());
    GROUP("gamepads", gamepads());
    GROUP("gestures", gestures());
    GROUP("touches", touches());
    GROUP("sequences", sequences());
    GROUP("codepoints", codepoints());
    GROUP("sizes_with_lists", sizes_with_lists());
    GROUP("fonts", fonts());
    GROUP("atlases", atlases());
    GROUP("mesh_materials", mesh_materials());
    GROUP("images", images(argv[2]));
    GROUP("image_rectangles", image_rectangles());
    GROUP("image_points", image_points());
    GROUP("image_levels", image_levels());
    GROUP("image_large_numbers", image_large_numbers());
    GROUP("image_formats", image_formats(argv[2]));
    GROUP("audio", audio(argv[1]));
    GROUP("textures", textures());
    GROUP("freed_images", freed_images());
    GROUP("freed_sounds", freed_sounds(argv[1]));
    GROUP("shared_samples", shared_samples());
    GROUP("shared_samples_in_threads", shared_samples_in_threads());
    GROUP("music_owns_file", music_owns_file(argv[1], argv[2]));
    GROUP("freed_animations", freed_animations(argv[2]));
    GROUP("freed_in_window", freed_in_window());
    GROUP("freed_in_a_thread", freed_in_a_thread());
    iron_runtime_shutdown();
    return 0;
}
