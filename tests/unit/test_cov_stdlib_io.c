/*
 * Coverage tests for src/stdlib/iron_io.c, the C side of stdlib/io.iron.
 *
 * Every function of the io module is called against a real file system:
 * each test gets a fresh directory under the temporary directory, and
 * tearDown removes it. Nothing is mocked.
 *
 * An operation that fails leaves the reason in this thread's last file
 * error (#1868): its kind (IRON_ERR_IO_*), the system's error number when
 * the system refused, and a count. The tests read it the way io.iron does,
 * through iron_io_error_code() and Iron_filehandle__error_*.
 *
 * Iron_io__read_line is tested with stdin reopened on a sandbox file.
 */

#include "stdlib/iron_io.h"
#include "runtime/iron_errors.h"
#include "runtime/iron_runtime.h"
#include "unity.h"

#include <errno.h>
#include <stdatomic.h>
#include "support/posix_test.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

/* ── Unity boilerplate + per-test sandbox ────────────────────────────────── */

/* Use a per-pid subdirectory so parallel ctest runs don't collide. Each
 * test creates files under this directory and tearDown rm -rf's the lot. */
static char   s_sandbox[256];
static size_t s_sandbox_len;

static Iron_String make_str(const char *s) {
    return iron_string_from_literal(s, strlen(s));
}

/* mkpath joins the sandbox with a relative name and returns a new
 * Iron_String. Caller owns any heap allocation inside the result. */
static Iron_String mkpath(const char *rel) {
    char buf[512];
    snprintf(buf, sizeof(buf), "%s/%s", s_sandbox, rel);
    return iron_string_from_literal(buf, strlen(buf));
}

static void release_string_list(Iron_List_Iron_String *list) {
    for (int64_t i = 0; i < list->count; i++)
        iron_string_release(&list->items[i]);
    Iron_List_Iron_String_free(list);
}

/* Best-effort teardown: unlink every file we might have written under
 * the sandbox, then rmdir the sandbox itself. We only place plain files
 * inside s_sandbox (no nested directories), so a single-level sweep is
 * sufficient. Using direct libc (unlink/rmdir) instead of iron_io to
 * avoid recursive coverage-of-coverage-path. */
static void sandbox_nuke(void) {
    char path[512];
    const char *names[] = {
        "a.txt", "b.txt", "c.txt", "hello.txt", "lines.txt", "append.txt",
        "bytes.bin", "bounded.bin", "copied.bin", "moved.bin", "written.txt",
        "nope.txt", "spare.bin", "race-source.bin", "race-target.bin", "stdin.txt", NULL
    };
    for (int i = 0; names[i]; i++) {
        snprintf(path, sizeof(path), "%s/%s", s_sandbox, names[i]);
        unlink(path);
    }
    rmdir(s_sandbox);
}

/* What the last file operation of this thread left behind. */
static void expect_no_error(void) {
    TEST_ASSERT_EQUAL_INT64(0, iron_io_error_code());
    TEST_ASSERT_EQUAL_INT64(0, Iron_filehandle__error_code());
    TEST_ASSERT_EQUAL_INT64(0, Iron_filehandle__error_errno());
}

static void expect_error(int64_t kind, int64_t sys_errno, int64_t count) {
    TEST_ASSERT_EQUAL_INT64(kind, iron_io_error_code());
    TEST_ASSERT_EQUAL_INT64(kind, Iron_filehandle__error_code());
    TEST_ASSERT_EQUAL_INT64(sys_errno, Iron_filehandle__error_errno());
    TEST_ASSERT_EQUAL_INT64(count, Iron_filehandle__error_count());
}

/* Writes `count` raw bytes (zero bytes included) as the file's contents. */
static int64_t write_raw(Iron_String path, const uint8_t *data, size_t count) {
    Iron_String content = iron_string_from_cstr((const char *)data, count);
    int64_t code = Iron_io__write(path, content);
    iron_string_release(&content);
    return code;
}

void setUp(void) {
    iron_runtime_init(0, NULL);
    snprintf(s_sandbox, sizeof(s_sandbox),
             IRON_TEST_TMP "/iron_cov_io_%d", (int)getpid());
    s_sandbox_len = strlen(s_sandbox);
    /* Created through the io API: the plain case, then the case of a
     * directory that is already there, which is success. */
    rmdir(s_sandbox);  /* left by a run that crashed */
    Iron_String dir = iron_string_from_literal(s_sandbox, s_sandbox_len);
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__create_dir(dir));
    expect_no_error();
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__create_dir(dir));
    expect_no_error();
}

void tearDown(void) {
    sandbox_nuke();
    iron_runtime_shutdown();
}

/* ── write + read ────────────────────────────────────────────────────────── */

void test_io_write_then_read(void) {
    Iron_String path = mkpath("hello.txt");
    Iron_String body = make_str("hello inline wrapper");

    TEST_ASSERT_EQUAL_INT64(0, Iron_io__write(path, body));
    expect_no_error();

    Iron_String content = Iron_io__read(path, INT64_MAX);
    expect_no_error();
    TEST_ASSERT_EQUAL_STRING("hello inline wrapper", iron_string_cstr(&content));
    iron_string_release(&content);
}

void test_io_write_then_read_bytes(void) {
    Iron_String path = mkpath("bytes.bin");
    const uint8_t data[] = {0x01, 0x02, 0x03, 0xff, 0xfe};

    TEST_ASSERT_EQUAL_INT64(0, write_raw(path, data, sizeof(data)));
    expect_no_error();

    Iron_String bytes = Iron_io__read(path, INT64_MAX);
    expect_no_error();
    TEST_ASSERT_EQUAL_size_t(sizeof(data), iron_string_byte_len(&bytes));
    TEST_ASSERT_EQUAL_MEMORY(data, iron_string_cstr(&bytes), sizeof(data));
    iron_string_release(&bytes);
}

/* A file that is not there: "" with NOT_FOUND, and the system's error
 * number and message are kept. */
void test_io_read_missing_keeps_system_error(void) {
    Iron_String content = Iron_io__read(mkpath("nope.txt"), INT64_MAX);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&content));
    expect_error(IRON_ERR_IO_NOT_FOUND, ENOENT, 0);
    Iron_String message = Iron_filehandle__error_message();
    TEST_ASSERT_EQUAL_STRING(strerror(ENOENT), iron_string_cstr(&message));
    iron_string_release(&message);
    iron_string_release(&content);

    /* The next operation that succeeds clears it. */
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__write(mkpath("hello.txt"), make_str("x")));
    expect_no_error();
}

/* An empty path, or one holding a zero byte, names no file. */
void test_io_invalid_path(void) {
    Iron_String content = Iron_io__read(make_str(""), 16);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&content));
    expect_error(IRON_ERR_IO_INVALID_ARGUMENT, 0, 0);
    iron_string_release(&content);

    Iron_String with_zero = iron_string_from_cstr("a\0b", 3);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_INVALID_ARGUMENT,
                            Iron_io__write(with_zero, make_str("x")));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_INVALID_ARGUMENT, iron_io_error_code());
    TEST_ASSERT_FALSE(Iron_io_file_exists(make_str("a")));
    iron_string_release(&with_zero);
}

#ifdef __linux__
/* A device with no room: the write fails as DISK_FULL with the system's
 * error number, and nothing reached the file. */
void test_io_write_disk_full(void) {
    Iron_String full = make_str("/dev/full");
    if (!Iron_io_file_exists(full)) TEST_IGNORE_MESSAGE("no /dev/full here");
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_DISK_FULL,
                            Iron_io__write(full, make_str("no room")));
    expect_error(IRON_ERR_IO_DISK_FULL, ENOSPC, 0);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_DISK_FULL,
                            Iron_io__append(full, make_str("no room")));
    expect_error(IRON_ERR_IO_DISK_FULL, ENOSPC, 0);
}
#endif

/* ── append ──────────────────────────────────────────────────────────────── */

void test_io_append_file(void) {
    Iron_String path = mkpath("append.txt");

    TEST_ASSERT_EQUAL_INT64(0, Iron_io__write(path, make_str("one\n")));

    TEST_ASSERT_EQUAL_INT64(0, Iron_io__append(path, make_str("two\n")));
    expect_no_error();
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__append(path, make_str("three\n")));
    expect_no_error();

    Iron_String content = Iron_io__read(path, INT64_MAX);
    expect_no_error();
    TEST_ASSERT_EQUAL_STRING("one\ntwo\nthree\n", iron_string_cstr(&content));
    iron_string_release(&content);

    /* A path whose directory is missing cannot be opened. */
    Iron_String bad = make_str("/nonexistent/dir/x.txt");
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_NOT_FOUND,
                            Iron_io__append(bad, make_str("...")));
    expect_error(IRON_ERR_IO_NOT_FOUND, ENOENT, 0);
}

/* ── list ────────────────────────────────────────────────────────────────── */

void test_io_list_files_happy_path(void) {
    Iron_io__write(mkpath("a.txt"), make_str("alpha"));
    Iron_io__write(mkpath("b.txt"), make_str("bravo"));
    Iron_io__write(mkpath("c.txt"), make_str("charlie"));

    Iron_String dir = iron_string_from_literal(s_sandbox, s_sandbox_len);
    Iron_String listing = Iron_io__list(dir);
    expect_no_error();

    /* One name per line, in the order the file system gives them, without
     * "." and "..". */
    const char *out = iron_string_cstr(&listing);
    TEST_ASSERT_NOT_NULL(strstr(out, "a.txt\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "b.txt\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "c.txt\n"));
    TEST_ASSERT_EQUAL_size_t(18, iron_string_byte_len(&listing));
    iron_string_release(&listing);
}

void test_io_list_files_nonexistent(void) {
    Iron_String bad = make_str(IRON_TEST_TMP "/iron_cov_io_totally_nonexistent_dir");
    Iron_String listing = Iron_io__list(bad);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&listing));
    expect_error(IRON_ERR_IO_NOT_FOUND, ENOENT, 0);
    iron_string_release(&listing);

    /* A file is not a directory. */
    Iron_String file = mkpath("a.txt");
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__write(file, make_str("alpha")));
    listing = Iron_io__list(file);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&listing));
    expect_error(IRON_ERR_IO_NOT_DIRECTORY, ENOTDIR, 0);
    iron_string_release(&listing);
}

void test_io_list_files_buffer_growth(void) {
    /* Enough files that the 1024-byte first buffer has to grow: 80 names
     * of 12 bytes and a newline each. */
    char rel[32];
    for (int i = 0; i < 80; i++) {
        snprintf(rel, sizeof(rel), "grow_%03d.txt", i);
        Iron_io__write(mkpath(rel), make_str("x"));
    }

    Iron_String dir = iron_string_from_literal(s_sandbox, s_sandbox_len);
    Iron_String listing = Iron_io__list(dir);
    expect_no_error();
    const char *out = iron_string_cstr(&listing);
    TEST_ASSERT_NOT_NULL(strstr(out, "grow_000.txt"));
    TEST_ASSERT_NOT_NULL(strstr(out, "grow_079.txt"));
    TEST_ASSERT_EQUAL_size_t(80 * 13, iron_string_byte_len(&listing));
    iron_string_release(&listing);

    /* Remove the extra files so sandbox_nuke can remove the directory. */
    char full[512];
    for (int i = 0; i < 80; i++) {
        snprintf(full, sizeof(full), "%s/grow_%03d.txt", s_sandbox, i);
        unlink(full);
    }
}

/* ── create_dir, delete ──────────────────────────────────────────────────── */

void test_io_create_dir_on_file(void) {
    /* A directory that is already there is success (setUp checks it); a
     * file of that name is ALREADY_EXISTS. */
    Iron_String file = mkpath("a.txt");
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__write(file, make_str("a file")));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_ALREADY_EXISTS, Iron_io__create_dir(file));
    expect_error(IRON_ERR_IO_ALREADY_EXISTS, EEXIST, 0);
    TEST_ASSERT_FALSE(Iron_io_is_dir(file));

    /* Parents are not created. */
    Iron_String deep = mkpath("missing/child");
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_NOT_FOUND, Iron_io__create_dir(deep));
    expect_error(IRON_ERR_IO_NOT_FOUND, ENOENT, 0);
}

void test_io_delete(void) {
    Iron_String file = mkpath("a.txt");
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__write(file, make_str("to be deleted")));
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__delete(file));
    expect_no_error();
    TEST_ASSERT_FALSE(Iron_io_file_exists(file));

    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_NOT_FOUND, Iron_io__delete(file));
    expect_error(IRON_ERR_IO_NOT_FOUND, ENOENT, 0);
}

/* ── path helpers ────────────────────────────────────────────────────────── */

void test_io_basename(void) {
    Iron_String r1 = Iron_io_basename(make_str("/tmp/foo/bar.iron"));
    TEST_ASSERT_EQUAL_STRING("bar.iron", iron_string_cstr(&r1));

    /* No slash in the path: basename returns the whole thing */
    Iron_String r2 = Iron_io_basename(make_str("just-a-name.txt"));
    TEST_ASSERT_EQUAL_STRING("just-a-name.txt", iron_string_cstr(&r2));

    /* Trailing slash — basename returns empty (the char after `/`) */
    Iron_String r3 = Iron_io_basename(make_str("/tmp/foo/"));
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&r3));
    iron_string_release(&r1);
    iron_string_release(&r2);
    iron_string_release(&r3);
}

void test_io_dirname(void) {
    Iron_String r1 = Iron_io_dirname(make_str("/tmp/foo/bar.iron"));
    TEST_ASSERT_EQUAL_STRING("/tmp/foo", iron_string_cstr(&r1));

    /* No slash — returns "." */
    Iron_String r2 = Iron_io_dirname(make_str("bare"));
    TEST_ASSERT_EQUAL_STRING(".", iron_string_cstr(&r2));

    /* Slash at position 0 — returns "/" (the last == p branch) */
    Iron_String r3 = Iron_io_dirname(make_str("/root"));
    TEST_ASSERT_EQUAL_STRING("/", iron_string_cstr(&r3));
    iron_string_release(&r1);
    iron_string_release(&r2);
    iron_string_release(&r3);
}

void test_io_join_path(void) {
    Iron_String j1 = Iron_io_join_path(make_str("/tmp/foo"),
                                        make_str("bar.iron"));
    TEST_ASSERT_EQUAL_STRING("/tmp/foo/bar.iron", iron_string_cstr(&j1));

    /* Trailing slash stripping */
    Iron_String j2 = Iron_io_join_path(make_str("/tmp/foo///"),
                                        make_str("baz.iron"));
    TEST_ASSERT_EQUAL_STRING("/tmp/foo/baz.iron", iron_string_cstr(&j2));
    iron_string_release(&j1);
    iron_string_release(&j2);
}

void test_io_extension(void) {
    Iron_String e1 = Iron_io_extension(make_str("hello.iron"));
    TEST_ASSERT_EQUAL_STRING("iron", iron_string_cstr(&e1));

    Iron_String e2 = Iron_io_extension(make_str("README"));
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&e2));

    /* Dotfile in filename — no extension */
    Iron_String e3 = Iron_io_extension(make_str(".gitignore"));
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&e3));

    /* Multi-dot — keeps the last segment */
    Iron_String e4 = Iron_io_extension(make_str("/path/to/archive.tar.gz"));
    TEST_ASSERT_EQUAL_STRING("gz", iron_string_cstr(&e4));
    iron_string_release(&e1);
    iron_string_release(&e2);
    iron_string_release(&e3);
    iron_string_release(&e4);
}

void test_io_is_dir(void) {
    /* True path: the sandbox itself */
    Iron_String dir = iron_string_from_literal(s_sandbox, s_sandbox_len);
    TEST_ASSERT_TRUE(Iron_io_is_dir(dir));

    /* False path: a plain file */
    Iron_String path = mkpath("a.txt");
    Iron_io__write(path, make_str("not a dir"));
    TEST_ASSERT_FALSE(Iron_io_is_dir(path));

    /* Nonexistent path: stat fails, returns false */
    Iron_String missing = mkpath("nonexistent");
    TEST_ASSERT_FALSE(Iron_io_is_dir(missing));
}

/* ── read_lines ──────────────────────────────────────────────────────────── */

void test_io_read_lines(void) {
    Iron_String path = mkpath("lines.txt");
    Iron_io__write(path, make_str("line one\nline two\nline three\n"));

    Iron_List_Iron_String lines = Iron_io__read_lines(path);
    expect_no_error();
    /* The last line ending does not start a fourth line. */
    TEST_ASSERT_EQUAL_INT64(3, lines.count);
    TEST_ASSERT_EQUAL_STRING("line one",   iron_string_cstr(&lines.items[0]));
    TEST_ASSERT_EQUAL_STRING("line two",   iron_string_cstr(&lines.items[1]));
    TEST_ASSERT_EQUAL_STRING("line three", iron_string_cstr(&lines.items[2]));

    /* A file that is not there: an empty list, and the reason. */
    Iron_String missing = mkpath("nope.txt");
    Iron_List_Iron_String empty = Iron_io__read_lines(missing);
    TEST_ASSERT_EQUAL_INT64(0, empty.count);
    expect_error(IRON_ERR_IO_NOT_FOUND, ENOENT, 0);
    release_string_list(&lines);
    release_string_list(&empty);
}

void test_io_read_lines_mixed_endings(void) {
    Iron_String path = mkpath("lines.txt");
    const uint8_t input[] = "\r\none\r\r\na\0b\n\nlast\r";
    TEST_ASSERT_EQUAL_INT64(0, write_raw(path, input, sizeof(input) - 1));
    Iron_List_Iron_String lines = Iron_io__read_lines(path);
    expect_no_error();
    TEST_ASSERT_EQUAL_INT64(5, lines.count);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&lines.items[0]));
    TEST_ASSERT_EQUAL_STRING("one\r", iron_string_cstr(&lines.items[1]));
    TEST_ASSERT_EQUAL_size_t(3, iron_string_byte_len(&lines.items[2]));
    TEST_ASSERT_EQUAL_MEMORY("a\0b", iron_string_cstr(&lines.items[2]), 3);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&lines.items[3]));
    TEST_ASSERT_EQUAL_STRING("last\r", iron_string_cstr(&lines.items[4]));
    release_string_list(&lines);

    /* An empty file has no lines, and that is not a failure. */
    TEST_ASSERT_EQUAL_INT64(0, write_raw(path, input, 0));
    lines = Iron_io__read_lines(path);
    TEST_ASSERT_EQUAL_INT64(0, lines.count);
    expect_no_error();
    release_string_list(&lines);
    iron_string_release(&path);
}

/* ── bounded reads, info, copy, move ─────────────────────────────────────── */

void test_io_bounded_binary_roundtrip(void) {
    Iron_String path = mkpath("bounded.bin");
    const uint8_t payload[] = {0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff};
    TEST_ASSERT_EQUAL_INT64(0, write_raw(path, payload, sizeof(payload)));
    expect_no_error();
    Iron_FileInfo written = Iron_io__info(path);
    TEST_ASSERT_EQUAL_INT64((int64_t)sizeof(payload), written.size);

    Iron_String read = Iron_io__read(path, 64);
    expect_no_error();
    TEST_ASSERT_EQUAL_size_t(sizeof(payload), iron_string_byte_len(&read));
    TEST_ASSERT_EQUAL_MEMORY(payload, iron_string_cstr(&read), sizeof(payload));

    const uint8_t suffix[] = {0xa5, 0x00};
    Iron_String suffix_data = iron_string_from_cstr(
        (const char *)suffix, sizeof(suffix));
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__append(path, suffix_data));
    expect_no_error();
    const uint8_t combined[] = {0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff, 0xa5, 0x00};
    Iron_String appended_read = Iron_io__read(path, 64);
    expect_no_error();
    TEST_ASSERT_EQUAL_size_t(sizeof(combined),
                             iron_string_byte_len(&appended_read));
    TEST_ASSERT_EQUAL_MEMORY(combined, iron_string_cstr(&appended_read),
                             sizeof(combined));

    /* A limit of exactly the file's size lets it through. */
    Iron_String exact = Iron_io__read(path, (int64_t)sizeof(combined));
    expect_no_error();
    TEST_ASSERT_EQUAL_size_t(sizeof(combined), iron_string_byte_len(&exact));

    /* Over the limit: nothing is returned and the count is the limit. */
    Iron_String limited = Iron_io__read(path, 3);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&limited));
    expect_error(IRON_ERR_IO_TOO_LARGE, 0, 3);

    /* A negative limit lets nothing through. */
    Iron_String negative = Iron_io__read(path, -1);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&negative));
    expect_error(IRON_ERR_IO_TOO_LARGE, 0, 0);

    iron_string_release(&suffix_data);
    iron_string_release(&read);
    iron_string_release(&appended_read);
    iron_string_release(&exact);
    iron_string_release(&limited);
    iron_string_release(&negative);
}

void test_io_text_append_info_copy_move(void) {
    Iron_String source = mkpath("bounded.bin");
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__write(source, make_str("alpha")));
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__append(source, make_str(" beta")));

    Iron_String text = Iron_io__read(source, 64);
    expect_no_error();
    TEST_ASSERT_EQUAL_STRING("alpha beta", iron_string_cstr(&text));
    iron_string_release(&text);

    Iron_FileInfo info = Iron_io__info(source);
    expect_no_error();
    TEST_ASSERT_TRUE(info.exists);
    TEST_ASSERT_TRUE(info.is_file);
    TEST_ASSERT_FALSE(info.is_dir);
    TEST_ASSERT_EQUAL_INT64(10, info.size);

    Iron_String copied_path = mkpath("copied.bin");
    TEST_ASSERT_EQUAL_INT64(10, Iron_io__copy(source, copied_path, false));
    expect_no_error();
    TEST_ASSERT_FALSE(Iron_io__error_on_destination());

    /* The destination is there and may not be replaced: the failure is
     * about the destination, and the system was not asked. */
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__copy(source, copied_path, false));
    expect_error(IRON_ERR_IO_ALREADY_EXISTS, 0, 0);
    TEST_ASSERT_TRUE(Iron_io__error_on_destination());

    /* Overwriting a different existing file is not a self-copy (Windows
     * stat() reports st_ino 0 for every file, so dev/ino cannot tell). */
    TEST_ASSERT_EQUAL_INT64(10, Iron_io__copy(source, copied_path, true));
    expect_no_error();
    TEST_ASSERT_FALSE(Iron_io__error_on_destination());

    TEST_ASSERT_EQUAL_INT64(0, Iron_io__copy(source, source, true));
    expect_error(IRON_ERR_IO_INVALID_ARGUMENT, 0, 0);
    TEST_ASSERT_TRUE(Iron_io__error_on_destination());
    Iron_String source_after_self_copy = Iron_io__read(source, 64);
    expect_no_error();
    TEST_ASSERT_EQUAL_STRING("alpha beta",
                             iron_string_cstr(&source_after_self_copy));
    iron_string_release(&source_after_self_copy);

    Iron_String sandbox = iron_string_from_literal(s_sandbox, s_sandbox_len);
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__copy(sandbox, copied_path, true));
    expect_error(IRON_ERR_IO_IS_DIRECTORY, 0, 0);
    TEST_ASSERT_FALSE(Iron_io__error_on_destination());

    /* A source that is not there: the failure is about the source. */
    Iron_String missing = mkpath("nope.txt");
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__copy(missing, copied_path, true));
    expect_error(IRON_ERR_IO_NOT_FOUND, ENOENT, 0);
    TEST_ASSERT_FALSE(Iron_io__error_on_destination());
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_NOT_FOUND,
                            Iron_io__move(missing, copied_path, true));
    expect_error(IRON_ERR_IO_NOT_FOUND, ENOENT, 0);
    TEST_ASSERT_FALSE(Iron_io__error_on_destination());

    /* A destination whose directory is missing: about the destination. */
    Iron_String no_dir = mkpath("missing/copied.bin");
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__copy(source, no_dir, false));
    expect_error(IRON_ERR_IO_NOT_FOUND, ENOENT, 0);
    TEST_ASSERT_TRUE(Iron_io__error_on_destination());
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_NOT_FOUND,
                            Iron_io__move(source, no_dir, false));
    expect_error(IRON_ERR_IO_NOT_FOUND, ENOENT, 0);
    TEST_ASSERT_TRUE(Iron_io__error_on_destination());
    TEST_ASSERT_TRUE(Iron_io_file_exists(source));

    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_INVALID_ARGUMENT,
                            Iron_io__move(source, source, true));
    expect_error(IRON_ERR_IO_INVALID_ARGUMENT, 0, 0);
    Iron_FileInfo source_after_move = Iron_io__info(source);
    TEST_ASSERT_TRUE(source_after_move.exists);

    Iron_String moved_path = mkpath("moved.bin");
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__move(copied_path, moved_path, false));
    expect_no_error();
    Iron_FileInfo copied_after_move = Iron_io__info(copied_path);
    /* A path that does not exist is not a failure of info. */
    expect_no_error();
    Iron_FileInfo moved_info = Iron_io__info(moved_path);
    TEST_ASSERT_FALSE(copied_after_move.exists);
    TEST_ASSERT_TRUE(moved_info.exists);
    TEST_ASSERT_EQUAL_INT64(10, moved_info.size);

    Iron_String spare_path = mkpath("spare.bin");
    TEST_ASSERT_EQUAL_INT64(10, Iron_io__copy(source, spare_path, false));
    expect_no_error();
    /* A move onto an existing file is refused unless it may replace it. */
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_ALREADY_EXISTS,
                            Iron_io__move(spare_path, moved_path, false));
    expect_error(IRON_ERR_IO_ALREADY_EXISTS, 0, 0);
    TEST_ASSERT_TRUE(Iron_io__error_on_destination());
    TEST_ASSERT_TRUE(Iron_io_file_exists(spare_path));
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__move(spare_path, moved_path, true));
    expect_no_error();
    Iron_FileInfo spare_after_move = Iron_io__info(spare_path);
    TEST_ASSERT_FALSE(spare_after_move.exists);
}

void test_io_info(void) {
    Iron_String sandbox = iron_string_from_literal(s_sandbox, s_sandbox_len);
    Iron_FileInfo dir = Iron_io__info(sandbox);
    expect_no_error();
    TEST_ASSERT_TRUE(dir.exists);
    TEST_ASSERT_TRUE(dir.is_dir);
    TEST_ASSERT_FALSE(dir.is_file);
    TEST_ASSERT_EQUAL_INT64(0, dir.size);
    TEST_ASSERT_TRUE(dir.modified_unix > 0);

    Iron_FileInfo missing = Iron_io__info(mkpath("nope.txt"));
    expect_no_error();
    TEST_ASSERT_FALSE(missing.exists);
    TEST_ASSERT_FALSE(missing.is_file);
    TEST_ASSERT_FALSE(missing.is_dir);

    /* A path that cannot name a file is a failure, not "does not exist". */
    Iron_FileInfo invalid = Iron_io__info(make_str(""));
    TEST_ASSERT_FALSE(invalid.exists);
    expect_error(IRON_ERR_IO_INVALID_ARGUMENT, 0, 0);

    /* Neither is a path that goes through a file. */
    Iron_String file = mkpath("a.txt");
    TEST_ASSERT_EQUAL_INT64(0, Iron_io__write(file, make_str("alpha")));
    Iron_FileInfo through = Iron_io__info(mkpath("a.txt/child"));
    TEST_ASSERT_FALSE(through.exists);
    expect_error(IRON_ERR_IO_NOT_DIRECTORY, ENOTDIR, 0);
}

typedef struct MoveRaceArgs {
    Iron_String source;
    Iron_String destination;
    atomic_bool *start;
    int64_t moved;
    bool on_destination;
    int create_error;
} MoveRaceArgs;

static void *move_race_mover(void *opaque) {
    MoveRaceArgs *args = (MoveRaceArgs *)opaque;
    while (!atomic_load_explicit(args->start, memory_order_acquire)) { }
    args->moved = Iron_io__move(args->source, args->destination, false);
    /* The last file error belongs to the thread that made the call. */
    args->on_destination = Iron_io__error_on_destination();
    if (args->moved != iron_io_error_code()) args->moved = -1;
    return NULL;
}

static void *move_race_creator(void *opaque) {
    MoveRaceArgs *args = (MoveRaceArgs *)opaque;
    while (!atomic_load_explicit(args->start, memory_order_acquire)) { }
    const char winner[] = "creator";
    FILE *file = fopen(iron_string_cstr(&args->destination), "wbx");
    if (!file) {
        args->create_error = errno;
        return NULL;
    }
    size_t written = fwrite(winner, 1, sizeof(winner) - 1, file);
    int close_error = fclose(file);
    args->create_error = written == sizeof(winner) - 1 && close_error == 0
        ? 0 : EIO;
    return NULL;
}

void test_io_no_overwrite_move_is_atomic_against_creator(void) {
    Iron_String source = mkpath("race-source.bin");
    Iron_String destination = mkpath("race-target.bin");

    for (int round = 0; round < 500; round++) {
        unlink(iron_string_cstr(&source));
        unlink(iron_string_cstr(&destination));
        TEST_ASSERT_EQUAL_INT64(0, Iron_io__write(source, make_str("source")));

        atomic_bool start;
        atomic_init(&start, false);
        MoveRaceArgs args = {
            .source = source,
            .destination = destination,
            .start = &start,
            .moved = -1,
            .on_destination = false,
            .create_error = -1,
        };
        pthread_t mover;
        pthread_t creator;
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&mover, NULL,
                                                move_race_mover, &args));
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&creator, NULL,
                                                move_race_creator, &args));
        atomic_store_explicit(&start, true, memory_order_release);
        TEST_ASSERT_EQUAL_INT(0, pthread_join(mover, NULL));
        TEST_ASSERT_EQUAL_INT(0, pthread_join(creator, NULL));

        Iron_String final = Iron_io__read(destination, 16);
        /* The mover's failure stays in its own thread. */
        expect_no_error();
        if (args.moved == 0) {
            TEST_ASSERT_EQUAL_INT(EEXIST, args.create_error);
            TEST_ASSERT_EQUAL_STRING("source", iron_string_cstr(&final));
            TEST_ASSERT_FALSE(Iron_io_file_exists(source));
        } else {
            TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_ALREADY_EXISTS, args.moved);
            TEST_ASSERT_TRUE(args.on_destination);
            TEST_ASSERT_EQUAL_INT(0, args.create_error);
            TEST_ASSERT_EQUAL_STRING("creator", iron_string_cstr(&final));
            TEST_ASSERT_TRUE(Iron_io_file_exists(source));
        }
        iron_string_release(&final);
    }
}

/* #572: joining onto "" keeps a relative path relative. */
void test_io_join_path_empty_base(void) {
    Iron_String j = Iron_io_join_path(make_str(""), make_str("x/y"));
    TEST_ASSERT_EQUAL_STRING("x/y", iron_string_cstr(&j));
    iron_string_release(&j);
}

/* #572: read_line returns a whole line of any length, zero bytes
 * included, without its LF or CRLF. An empty line is a line; only at the
 * end of the input does Iron_io__input_ended() say there was none. */
void test_io_read_line_long_and_binary(void) {
    Iron_String path = mkpath("stdin.txt");
    char *line = (char *)malloc(10001);
    TEST_ASSERT_NOT_NULL(line);
    for (int i = 0; i < 10000; i++) line[i] = (char)('a' + i % 26);
    line[5000] = '\0';
    FILE *f = fopen(iron_string_cstr(&path), "wb");
    TEST_ASSERT_NOT_NULL(f);
    fwrite(line, 1, 10000, f);
    fputs("\r\nshort\n\nlast", f);
    fclose(f);
    TEST_ASSERT_NOT_NULL(freopen(iron_string_cstr(&path), "rb", stdin));
    Iron_String a = Iron_io__read_line();
    TEST_ASSERT_FALSE(Iron_io__input_ended());
    TEST_ASSERT_EQUAL_size_t(10000, iron_string_byte_len(&a));
    TEST_ASSERT_EQUAL_MEMORY(line, iron_string_cstr(&a), 10000);
    Iron_String b = Iron_io__read_line();
    TEST_ASSERT_FALSE(Iron_io__input_ended());
    TEST_ASSERT_EQUAL_STRING("short", iron_string_cstr(&b));
    Iron_String blank = Iron_io__read_line();
    TEST_ASSERT_FALSE(Iron_io__input_ended());
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&blank));
    Iron_String c = Iron_io__read_line();
    TEST_ASSERT_FALSE(Iron_io__input_ended());
    TEST_ASSERT_EQUAL_STRING("last", iron_string_cstr(&c));
    Iron_String d = Iron_io__read_line();
    TEST_ASSERT_TRUE(Iron_io__input_ended());
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&d));
    /* And it stays ended. */
    Iron_String e = Iron_io__read_line();
    TEST_ASSERT_TRUE(Iron_io__input_ended());
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&e));
    iron_string_release(&a);
    iron_string_release(&b);
    iron_string_release(&blank);
    iron_string_release(&c);
    iron_string_release(&d);
    iron_string_release(&e);
    iron_string_release(&path);
    free(line);
}

/* #569: a directory cannot be read as a file. */
void test_io_read_directory(void) {
    Iron_String data = Iron_io__read(make_str(s_sandbox), 1024);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&data));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_IS_DIRECTORY, iron_io_error_code());
    iron_string_release(&data);

    Iron_List_Iron_String lines = Iron_io__read_lines(make_str(s_sandbox));
    TEST_ASSERT_EQUAL_INT64(0, lines.count);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_IS_DIRECTORY, iron_io_error_code());
    release_string_list(&lines);
}

/* ── main ────────────────────────────────────────────────────────────────── */

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_io_write_then_read);
    RUN_TEST(test_io_write_then_read_bytes);
    RUN_TEST(test_io_read_missing_keeps_system_error);
    RUN_TEST(test_io_invalid_path);
#ifdef __linux__
    RUN_TEST(test_io_write_disk_full);
#endif
    RUN_TEST(test_io_append_file);
    RUN_TEST(test_io_list_files_happy_path);
    RUN_TEST(test_io_list_files_nonexistent);
    RUN_TEST(test_io_list_files_buffer_growth);
    RUN_TEST(test_io_create_dir_on_file);
    RUN_TEST(test_io_delete);
    RUN_TEST(test_io_basename);
    RUN_TEST(test_io_dirname);
    RUN_TEST(test_io_join_path);
    RUN_TEST(test_io_join_path_empty_base);
    RUN_TEST(test_io_read_line_long_and_binary);
    RUN_TEST(test_io_read_directory);
    RUN_TEST(test_io_extension);
    RUN_TEST(test_io_is_dir);
    RUN_TEST(test_io_read_lines);
    RUN_TEST(test_io_read_lines_mixed_endings);
    RUN_TEST(test_io_bounded_binary_roundtrip);
    RUN_TEST(test_io_text_append_info_copy_move);
    RUN_TEST(test_io_info);
    RUN_TEST(test_io_no_overwrite_move_is_atomic_against_creator);
    return UNITY_END();
}
