/*
 * Phase 69 Plan 04 (COV-05): targeted coverage tests for
 *   - src/stdlib/iron_io.h  (baseline  0.00% line — 0 / 9)
 *   - src/stdlib/iron_io.c  (baseline 22.33% line — 48 / 215)
 *
 * Motivating incident: Phase 69 Plan 03 baseline flagged both files below
 * the 50% line-coverage floor mandated by COV-05. iron_io.h has three
 * static inline wrappers (Iron_io_read_file, Iron_io_list_files,
 * Iron_io_read_bytes) that forward to the *_result variants — llvm-cov
 * records them in whichever translation unit actually inlines them, and
 * no existing test exercises any of them. iron_io.c was partially
 * covered by tests/unit/test_stdlib.c (write_file, read_file_result,
 * file_exists, create_dir, delete_file) but the Phase 39 additions
 * (basename/dirname/join_path/extension/is_dir/append_file/read_lines),
 * the list_files directory walker, and the read_bytes wrappers were all
 * completely untested.
 *
 * Scope: NOT 100% coverage — 50% floor per CONTEXT.md "50% floor, not
 * 100% ceiling". Exercising every uncovered public function with at
 * least one happy-path input is sufficient.
 *
 * Strategy: use /tmp as a sandbox. Create a fresh directory, populate
 * it with a few files, then call every iron_io function against it.
 * Tear down at the end of every test. No mocking required; this is an
 * integration test against a real filesystem.
 *
 * Iron_io_read_line is tested with stdin reopened on a sandbox file.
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
        "nope.txt", "race-source.bin", "race-target.bin", "stdin.txt", NULL
    };
    for (int i = 0; names[i]; i++) {
        snprintf(path, sizeof(path), "%s/%s", s_sandbox, names[i]);
        unlink(path);
    }
    rmdir(s_sandbox);
}

void setUp(void) {
    iron_runtime_init(0, NULL);
    snprintf(s_sandbox, sizeof(s_sandbox),
             IRON_TEST_TMP "/iron_cov_io_%d", (int)getpid());
    s_sandbox_len = strlen(s_sandbox);
    /* Create via the iron_io API — exercises Iron_io_create_dir on the
     * happy path and the already-exists branch in one shot. */
    rmdir(s_sandbox);  /* belt & braces from a crashed prior run */
    Iron_String dir = iron_string_from_literal(s_sandbox, s_sandbox_len);
    Iron_Error err = Iron_io_create_dir(dir);
    TEST_ASSERT_EQUAL_INT(0, err.code);
    /* Second create_dir on the same path must hit the "already exists is
     * not an error" branch — this is the EEXIST arm that tests/unit/
     * test_stdlib.c's test_io_create_dir doesn't currently exercise. */
    err = Iron_io_create_dir(dir);
    TEST_ASSERT_EQUAL_INT(0, err.code);
}

void tearDown(void) {
    sandbox_nuke();
    iron_runtime_shutdown();
}

/* ── iron_io.c: write_file + read_file_result + read_file inline ─────────── */

/* This test covers the iron_io.h inline Iron_io_read_file wrapper (which
 * just forwards to the _result variant) AND exercises the non-error arm
 * of Iron_io_read_file_result's fseek/ftell dance. */
void test_io_read_file_inline_wrapper(void) {
    Iron_String path = mkpath("hello.txt");
    Iron_String body = make_str("hello inline wrapper");

    Iron_Error werr = Iron_io_write_file(path, body);
    TEST_ASSERT_EQUAL_INT(0, werr.code);

    /* The static inline wrapper — this is the only call site the header
     * has that will give iron_io.h any line coverage at all. */
    Iron_String content = Iron_io_read_file(path);
    TEST_ASSERT_EQUAL_STRING("hello inline wrapper", iron_string_cstr(&content));
    iron_string_release(&content);
}

/* ── iron_io.c: read_bytes_result + read_bytes inline wrapper ────────────── */

void test_io_read_bytes_inline_wrapper(void) {
    Iron_String path = mkpath("bytes.bin");
    const uint8_t data[] = {0x01, 0x02, 0x03, 0xff, 0xfe};

    /* Iron_io_write_bytes: not previously tested. */
    Iron_Error werr = Iron_io_write_bytes_raw(path, data, sizeof(data));
    TEST_ASSERT_EQUAL_INT(0, werr.code);

    /* Iron_io_read_bytes_result: uncovered at baseline. */
    Iron_Result_String_Error res = Iron_io_read_bytes_result(path);
    TEST_ASSERT_EQUAL_INT(0, res.v1.code);
    TEST_ASSERT_EQUAL_size_t(sizeof(data), iron_string_byte_len(&res.v0));

    /* Iron_io_read_bytes inline wrapper — gives iron_io.h coverage. */
    Iron_String bytes = Iron_io_read_bytes_legacy(path);
    TEST_ASSERT_EQUAL_size_t(sizeof(data), iron_string_byte_len(&bytes));
    iron_string_release(&res.v0);
    iron_string_release(&bytes);

    /* Write-file failure arm: write to an unwriteable path (/proc/self
     * on Linux) — skipped because it's platform-specific. The happy
     * path is enough for the 50% floor. */
}

/* ── iron_io.c: append_file ──────────────────────────────────────────────── */

void test_io_append_file(void) {
    Iron_String path = mkpath("append.txt");

    /* Seed with an initial write */
    Iron_Error werr = Iron_io_write_file(path, make_str("one\n"));
    TEST_ASSERT_EQUAL_INT(0, werr.code);

    /* Append twice */
    Iron_Error aerr = Iron_io_append_file(path, make_str("two\n"));
    TEST_ASSERT_EQUAL_INT(0, aerr.code);
    aerr = Iron_io_append_file(path, make_str("three\n"));
    TEST_ASSERT_EQUAL_INT(0, aerr.code);

    /* Read back and verify */
    Iron_Result_String_Error res = Iron_io_read_file_result(path);
    TEST_ASSERT_EQUAL_INT(0, res.v1.code);
    TEST_ASSERT_EQUAL_STRING("one\ntwo\nthree\n", iron_string_cstr(&res.v0));

    /* Append to an unopenable path: exercise the error arm */
    Iron_String bad = make_str("/nonexistent/dir/x.txt");
    Iron_Error bad_err = Iron_io_append_file(bad, make_str("..."));
    TEST_ASSERT_NOT_EQUAL_INT(0, bad_err.code);
    iron_string_release(&res.v0);
}

/* ── iron_io.c: list_files_result (the big one) ──────────────────────────── */

void test_io_list_files_happy_path(void) {
    /* Populate the sandbox with three files */
    Iron_io_write_file(mkpath("a.txt"), make_str("alpha"));
    Iron_io_write_file(mkpath("b.txt"), make_str("bravo"));
    Iron_io_write_file(mkpath("c.txt"), make_str("charlie"));

    Iron_String dir = iron_string_from_literal(s_sandbox, s_sandbox_len);
    Iron_Result_String_Error res = Iron_io_list_files_result(dir);
    TEST_ASSERT_EQUAL_INT(0, res.v1.code);

    /* The output is a newline-separated list of filenames. We don't
     * care about order (readdir is filesystem-defined) — just that all
     * three appear somewhere in the result. */
    const char *out = iron_string_cstr(&res.v0);
    TEST_ASSERT_NOT_NULL(strstr(out, "a.txt"));
    TEST_ASSERT_NOT_NULL(strstr(out, "b.txt"));
    TEST_ASSERT_NOT_NULL(strstr(out, "c.txt"));

    /* And the Iron_io_list_files inline wrapper for iron_io.h coverage. */
    Iron_String via_inline = Iron_io_list_files(dir);
    TEST_ASSERT_NOT_NULL(strstr(iron_string_cstr(&via_inline), "a.txt"));
    iron_string_release(&res.v0);
    iron_string_release(&via_inline);
}

void test_io_list_files_nonexistent(void) {
    /* Error arm: opendir returns NULL */
    Iron_String bad = make_str(IRON_TEST_TMP "/iron_cov_io_totally_nonexistent_dir");
    Iron_Result_String_Error res = Iron_io_list_files_result(bad);
    TEST_ASSERT_NOT_EQUAL_INT(0, res.v1.code);
    iron_string_release(&res.v0);
}

void test_io_list_files_buffer_growth(void) {
    /* Seed with enough files that the 1024-byte initial buffer is forced
     * to grow at least once. 64 files with 16-byte names ~= 1024 bytes. */
    char rel[32];
    for (int i = 0; i < 80; i++) {
        snprintf(rel, sizeof(rel), "grow_%03d.txt", i);
        Iron_io_write_file(mkpath(rel), make_str("x"));
    }

    Iron_String dir = iron_string_from_literal(s_sandbox, s_sandbox_len);
    Iron_Result_String_Error res = Iron_io_list_files_result(dir);
    TEST_ASSERT_EQUAL_INT(0, res.v1.code);
    const char *out = iron_string_cstr(&res.v0);
    TEST_ASSERT_NOT_NULL(strstr(out, "grow_000.txt"));
    TEST_ASSERT_NOT_NULL(strstr(out, "grow_079.txt"));
    iron_string_release(&res.v0);

    /* Tear down the extra files so sandbox_nuke can finish rmdir */
    for (int i = 0; i < 80; i++) {
        snprintf(rel, sizeof(rel), "%s/grow_%03d.txt", s_sandbox, i);
        unlink(rel);
    }
}

/* ── iron_io.c: path helpers (Phase 39 additions) ────────────────────────── */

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
    Iron_io_write_file(path, make_str("not a dir"));
    TEST_ASSERT_FALSE(Iron_io_is_dir(path));

    /* Nonexistent path: stat fails, returns false */
    Iron_String missing = mkpath("nonexistent");
    TEST_ASSERT_FALSE(Iron_io_is_dir(missing));
}

void test_io_read_lines(void) {
    Iron_String path = mkpath("lines.txt");
    Iron_io_write_file(path, make_str("line one\nline two\nline three\n"));

    Iron_List_Iron_String lines = Iron_io_read_lines(path);
    /* Trailing \n should have been stripped by the wrapper */
    TEST_ASSERT_EQUAL_INT64(3, lines.count);
    TEST_ASSERT_EQUAL_STRING("line one",   iron_string_cstr(&lines.items[0]));
    TEST_ASSERT_EQUAL_STRING("line two",   iron_string_cstr(&lines.items[1]));
    TEST_ASSERT_EQUAL_STRING("line three", iron_string_cstr(&lines.items[2]));

    /* Read-lines on a nonexistent file should return an empty list. */
    Iron_String missing = mkpath("nope.txt");
    Iron_List_Iron_String empty = Iron_io_read_lines(missing);
    TEST_ASSERT_EQUAL_INT64(0, empty.count);
    release_string_list(&lines);
    release_string_list(&empty);
}

void test_io_read_lines_mixed_endings(void) {
    Iron_String path = mkpath("lines.txt");
    const uint8_t input[] = "\r\none\r\r\na\0b\n\nlast\r";
    TEST_ASSERT_EQUAL_INT(0, Iron_io_write_bytes_raw(path, input, sizeof(input) - 1).code);
    Iron_List_Iron_String lines = Iron_io_read_lines(path);
    TEST_ASSERT_EQUAL_INT64(5, lines.count);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&lines.items[0]));
    TEST_ASSERT_EQUAL_STRING("one\r", iron_string_cstr(&lines.items[1]));
    TEST_ASSERT_EQUAL_size_t(3, iron_string_byte_len(&lines.items[2]));
    TEST_ASSERT_EQUAL_MEMORY("a\0b", iron_string_cstr(&lines.items[2]), 3);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&lines.items[3]));
    TEST_ASSERT_EQUAL_STRING("last\r", iron_string_cstr(&lines.items[4]));
    release_string_list(&lines);

    TEST_ASSERT_EQUAL_INT(0, Iron_io_write_bytes_raw(path, input, 0).code);
    lines = Iron_io_read_lines(path);
    TEST_ASSERT_EQUAL_INT64(0, lines.count);
    release_string_list(&lines);
    iron_string_release(&path);
}

void test_io_bounded_binary_roundtrip(void) {
    Iron_String path = mkpath("bounded.bin");
    const uint8_t payload[] = {0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff};
    Iron_String data = iron_string_from_cstr((const char *)payload,
                                             sizeof(payload));
    Iron_FileWriteResult written = Iron_io_write_bytes(path, data);
    TEST_ASSERT_EQUAL_INT64(0, written.error);
    TEST_ASSERT_EQUAL_INT64((int64_t)sizeof(payload), written.bytes);

    Iron_FileReadResult read = Iron_io_read_bytes(path, 64);
    TEST_ASSERT_EQUAL_INT64(0, read.error);
    TEST_ASSERT_EQUAL_size_t(sizeof(payload), iron_string_byte_len(&read.data));
    TEST_ASSERT_EQUAL_MEMORY(payload, iron_string_cstr(&read.data), sizeof(payload));

    const uint8_t suffix[] = {0xa5, 0x00};
    Iron_String suffix_data = iron_string_from_cstr(
        (const char *)suffix, sizeof(suffix));
    Iron_FileWriteResult appended = Iron_io_append_bytes(
        path, suffix_data);
    TEST_ASSERT_EQUAL_INT64(0, appended.error);
    TEST_ASSERT_EQUAL_INT64((int64_t)sizeof(suffix), appended.bytes);
    const uint8_t combined[] = {0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff, 0xa5, 0x00};
    Iron_FileReadResult appended_read = Iron_io_read_bytes(path, 64);
    TEST_ASSERT_EQUAL_INT64(0, appended_read.error);
    TEST_ASSERT_EQUAL_size_t(sizeof(combined),
                             iron_string_byte_len(&appended_read.data));
    TEST_ASSERT_EQUAL_MEMORY(combined, iron_string_cstr(&appended_read.data),
                             sizeof(combined));

    Iron_FileReadResult limited = Iron_io_read_bytes(path, 3);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_TOO_LARGE, limited.error);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&limited.data));
    iron_string_release(&data);
    iron_string_release(&suffix_data);
    Iron_filewriteresult_release(written);
    Iron_filereadresult_release(read);
    Iron_filewriteresult_release(appended);
    Iron_filereadresult_release(appended_read);
    Iron_filereadresult_release(limited);
}

void test_io_text_append_info_copy_move(void) {
    Iron_String source = mkpath("bounded.bin");
    Iron_FileWriteResult first = Iron_io_write_text(source, make_str("alpha"));
    Iron_FileWriteResult second = Iron_io_append_text(source, make_str(" beta"));
    TEST_ASSERT_EQUAL_INT64(0, first.error);
    TEST_ASSERT_EQUAL_INT64(0, second.error);

    Iron_FileReadResult text = Iron_io_read_text(source, 64);
    TEST_ASSERT_EQUAL_INT64(0, text.error);
    TEST_ASSERT_EQUAL_STRING("alpha beta", iron_string_cstr(&text.data));

    Iron_FileInfo info = Iron_io_file_info(source);
    TEST_ASSERT_TRUE(info.exists);
    TEST_ASSERT_TRUE(info.is_file);
    TEST_ASSERT_FALSE(info.is_dir);
    TEST_ASSERT_EQUAL_INT64(10, info.size);

    Iron_String copied_path = mkpath("copied.bin");
    Iron_FileWriteResult copied = Iron_io_copy_file(source, copied_path, false);
    TEST_ASSERT_EQUAL_INT64(0, copied.error);
    TEST_ASSERT_EQUAL_INT64(10, copied.bytes);
    Iron_FileWriteResult refused = Iron_io_copy_file(source, copied_path, false);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_ALREADY_EXISTS, refused.error);
    /* Overwriting a different existing file is not a self-copy (Windows
     * stat() reports st_ino 0 for every file, so dev/ino cannot tell). */
    Iron_FileWriteResult replaced = Iron_io_copy_file(source, copied_path, true);
    TEST_ASSERT_EQUAL_INT64(0, replaced.error);
    TEST_ASSERT_EQUAL_INT64(10, replaced.bytes);

    Iron_FileWriteResult self_copy = Iron_io_copy_file(source, source, true);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_INVALID_ARGUMENT, self_copy.error);
    Iron_FileReadResult source_after_self_copy = Iron_io_read_text(source, 64);
    TEST_ASSERT_EQUAL_INT64(0, source_after_self_copy.error);
    TEST_ASSERT_EQUAL_STRING("alpha beta",
                             iron_string_cstr(&source_after_self_copy.data));

    Iron_String sandbox = iron_string_from_literal(s_sandbox, s_sandbox_len);
    Iron_FileWriteResult directory_copy = Iron_io_copy_file(
        sandbox, copied_path, true);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_IS_DIRECTORY, directory_copy.error);

    Iron_FileWriteResult self_move = Iron_io_move_file(source, source, true);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_INVALID_ARGUMENT, self_move.error);
    Iron_FileInfo source_after_move = Iron_io_file_info(source);
    TEST_ASSERT_TRUE(source_after_move.exists);

    Iron_String moved_path = mkpath("moved.bin");
    Iron_FileWriteResult moved = Iron_io_move_file(copied_path, moved_path, false);
    TEST_ASSERT_EQUAL_INT64(0, moved.error);
    Iron_FileInfo copied_after_move = Iron_io_file_info(copied_path);
    Iron_FileInfo moved_info = Iron_io_file_info(moved_path);
    TEST_ASSERT_FALSE(copied_after_move.exists);
    TEST_ASSERT_TRUE(moved_info.exists);
    Iron_String spare_path = mkpath("spare.bin");
    Iron_FileWriteResult spare = Iron_io_copy_file(source, spare_path, false);
    TEST_ASSERT_EQUAL_INT64(0, spare.error);
    Iron_FileWriteResult replaced_move = Iron_io_move_file(spare_path, moved_path, true);
    TEST_ASSERT_EQUAL_INT64(0, replaced_move.error);
    Iron_FileInfo spare_after_move = Iron_io_file_info(spare_path);
    TEST_ASSERT_FALSE(spare_after_move.exists);
    Iron_filewriteresult_release(first);
    Iron_filewriteresult_release(second);
    Iron_filereadresult_release(text);
    Iron_fileinfo_release(info);
    Iron_filewriteresult_release(copied);
    Iron_filewriteresult_release(refused);
    Iron_filewriteresult_release(replaced);
    Iron_filewriteresult_release(spare);
    Iron_filewriteresult_release(replaced_move);
    Iron_fileinfo_release(spare_after_move);
    Iron_filewriteresult_release(self_copy);
    Iron_filereadresult_release(source_after_self_copy);
    Iron_filewriteresult_release(directory_copy);
    Iron_filewriteresult_release(self_move);
    Iron_fileinfo_release(source_after_move);
    Iron_filewriteresult_release(moved);
    Iron_fileinfo_release(copied_after_move);
    Iron_fileinfo_release(moved_info);
}

typedef struct MoveRaceArgs {
    Iron_String source;
    Iron_String destination;
    atomic_bool *start;
    Iron_FileWriteResult moved;
    int create_error;
} MoveRaceArgs;

static void *move_race_mover(void *opaque) {
    MoveRaceArgs *args = (MoveRaceArgs *)opaque;
    while (!atomic_load_explicit(args->start, memory_order_acquire)) { }
    args->moved = Iron_io_move_file(args->source, args->destination, false);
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
        Iron_FileWriteResult seeded = Iron_io_write_bytes(
            source, make_str("source"));
        TEST_ASSERT_EQUAL_INT64(0, seeded.error);

        atomic_bool start;
        atomic_init(&start, false);
        MoveRaceArgs args = {
            .source = source,
            .destination = destination,
            .start = &start,
            .moved = {0},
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

        Iron_FileReadResult final = Iron_io_read_bytes(destination, 16);
        TEST_ASSERT_EQUAL_INT64(0, final.error);
        if (args.moved.error == 0) {
            TEST_ASSERT_EQUAL_INT(EEXIST, args.create_error);
            TEST_ASSERT_EQUAL_STRING("source", iron_string_cstr(&final.data));
            Iron_FileInfo source_info = Iron_io_file_info(source);
            TEST_ASSERT_FALSE(source_info.exists);
            Iron_fileinfo_release(source_info);
        } else {
            TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_ALREADY_EXISTS,
                                    args.moved.error);
            TEST_ASSERT_EQUAL_INT(0, args.create_error);
            TEST_ASSERT_EQUAL_STRING("creator", iron_string_cstr(&final.data));
            Iron_FileInfo source_info = Iron_io_file_info(source);
            TEST_ASSERT_TRUE(source_info.exists);
            Iron_fileinfo_release(source_info);
        }
        Iron_filewriteresult_release(seeded);
        Iron_filewriteresult_release(args.moved);
        Iron_filereadresult_release(final);
    }
}

/* #572: joining onto "" keeps a relative path relative. */
void test_io_join_path_empty_base(void) {
    Iron_String j = Iron_io_join_path(make_str(""), make_str("x/y"));
    TEST_ASSERT_EQUAL_STRING("x/y", iron_string_cstr(&j));
    iron_string_release(&j);
}

/* #572: read_line returns a whole line of any length, zero bytes
 * included, without its LF or CRLF; "" at end of input. */
void test_io_read_line_long_and_binary(void) {
    Iron_String path = mkpath("stdin.txt");
    char *line = (char *)malloc(10001);
    TEST_ASSERT_NOT_NULL(line);
    for (int i = 0; i < 10000; i++) line[i] = (char)('a' + i % 26);
    line[5000] = '\0';
    FILE *f = fopen(iron_string_cstr(&path), "wb");
    TEST_ASSERT_NOT_NULL(f);
    fwrite(line, 1, 10000, f);
    fputs("\r\nshort\nlast", f);
    fclose(f);
    TEST_ASSERT_NOT_NULL(freopen(iron_string_cstr(&path), "rb", stdin));
    Iron_String a = Iron_io_read_line();
    TEST_ASSERT_EQUAL_size_t(10000, iron_string_byte_len(&a));
    TEST_ASSERT_EQUAL_MEMORY(line, iron_string_cstr(&a), 10000);
    Iron_String b = Iron_io_read_line();
    TEST_ASSERT_EQUAL_STRING("short", iron_string_cstr(&b));
    Iron_String c = Iron_io_read_line();
    TEST_ASSERT_EQUAL_STRING("last", iron_string_cstr(&c));
    Iron_String d = Iron_io_read_line();
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&d));
    iron_string_release(&a);
    iron_string_release(&b);
    iron_string_release(&c);
    iron_string_release(&d);
    iron_string_release(&path);
    free(line);
}

/* #569: a directory cannot be read as a file. */
void test_io_read_directory(void) {
    Iron_FileReadResult r = Iron_io_read_text(make_str(s_sandbox), 1024);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_IO_IS_DIRECTORY, r.error);
    TEST_ASSERT_EQUAL_size_t(0, iron_string_byte_len(&r.data));
    iron_string_release(&r.data);
    iron_string_release(&r.error_message);
}

/* ── main ────────────────────────────────────────────────────────────────── */

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_io_read_file_inline_wrapper);
    RUN_TEST(test_io_read_bytes_inline_wrapper);
    RUN_TEST(test_io_append_file);
    RUN_TEST(test_io_list_files_happy_path);
    RUN_TEST(test_io_list_files_nonexistent);
    RUN_TEST(test_io_list_files_buffer_growth);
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
    RUN_TEST(test_io_no_overwrite_move_is_atomic_against_creator);
    return UNITY_END();
}
