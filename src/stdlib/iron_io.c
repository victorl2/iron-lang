#include "iron_io.h"
#include "runtime/iron_errors.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>
#include "util/os.h"   /* dirent, mkdir, access on every platform */

/* A C copy of a path, or NULL (errno EINVAL) for an empty path or one
 * holding a zero byte: such a path cannot name a file, and handing its
 * prefix to the OS would act on a different file (#568). */
static char *io_path_cstr(Iron_String path) {
    size_t length = iron_string_byte_len(&path);
    const char *bytes = iron_string_cstr(&path);
    if (length == 0 || memchr(bytes, '\0', length) != NULL) {
        errno = EINVAL;
        return NULL;
    }
    char *copy = (char *)malloc(length + 1);
    if (!copy) {
        errno = ENOMEM;
        return NULL;
    }
    memcpy(copy, bytes, length);
    copy[length] = '\0';
    return copy;
}

/* ── Failure (#1868) ─────────────────────────────────────────────────────
 *
 * Every function of this file that Iron calls for an operation that can
 * fail starts by clearing this thread's last file error (iron_os.c) and
 * leaves the failure there: its kind (IRON_ERR_IO_*), the system's error
 * number when the system refused, and a count. io.iron reads it right
 * after the call and returns it as the IOError of the operation's Result.
 * For a copy or a move, io_on_destination says which of the two paths the
 * failure is about. */
#ifdef IRON_TASKS_VIRTUAL
static IronTaskSlot io_on_destination_slot;
#define io_on_destination (*(bool *)iron_task_slot(&io_on_destination_slot, sizeof(bool)))
#else
static _Thread_local bool io_on_destination = false;
#endif

static void io_begin(void) {
    iron_io_error_set(0, 0, 0);
    io_on_destination = false;
}

/* The failure for a system error number; returns its kind. */
static int64_t io_error_from_errno(int error) {
    int64_t code = iron_io_error_kind(error);
    iron_io_error_set(code, error, 0);
    return code;
}

/* The failure for a system error number on `path` (opened as a file or
 * not), with the kind every platform gives it; returns its kind. */
static int64_t io_error_at(const char *path, int error, bool opened_as_file) {
    int64_t code = iron_io_error_kind_at(path, &error, opened_as_file);
    iron_io_error_set(code, error, 0);
    return code;
}

/* A failure that is not the system's (or whose number was already kept by
 * io_error_from_errno). */
static void io_fail(int64_t code, int64_t count) {
    if (iron_io_error_code() != code) iron_io_error_set(code, 0, count);
}

bool Iron_io__error_on_destination(void) { return io_on_destination; }

typedef struct { Iron_String data; int64_t error; } IoRead;
typedef struct { int64_t bytes; int64_t error; } IoWrite;

static IoRead io_read_bounded(Iron_String path, int64_t max_bytes);

/* ── File system ─────────────────────────────────────────────────────────── */

bool Iron_io_file_exists(Iron_String path) {
    char *p = io_path_cstr(path);
    if (!p) return false;
    struct stat st;
    bool exists = stat(p, &st) == 0;
    free(p);
    return exists;
}

/* Makes the directory. One that is already there is success; a file of
 * that name is ALREADY_EXISTS. Parents are not created. */
int64_t Iron_io__create_dir(Iron_String path) {
    io_begin();
    char *p = io_path_cstr(path);
    if (!p) return io_error_from_errno(errno);
    /* WINDOWS-TODO: mkdir(path, mode) is POSIX. On Windows use _mkdir(path) from <direct.h> (no mode arg). */
    int result = mkdir(p, 0755);
    int saved = errno;
    if (result != 0 && saved == EEXIST) {
        struct stat st;
        if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) result = 0;
    }
    if (result != 0) {
        int64_t code = io_error_at(p, saved, false);
        free(p);
        return code;
    }
    free(p);
    return 0;
}

/* Removes the file, or the empty directory. */
int64_t Iron_io__delete(Iron_String path) {
    io_begin();
    char *p = io_path_cstr(path);
    if (!p) return io_error_from_errno(errno);
    int result = remove(p);
    int saved = errno;
#ifdef _WIN32
    /* The CRT remove() only unlinks files. POSIX remove() also removes
     * empty directories, which IO.delete_file has always supported. */
    if (result != 0 && saved == EACCES) {
        struct stat st;
        if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            result = rmdir(p);
            saved = errno;
        }
    }
#endif
    if (result != 0) {
        int64_t code = io_error_at(p, saved, false);
        free(p);
        return code;
    }
    free(p);
    return 0;
}

/* The entries of the directory, one per line, without "." and "..". */
Iron_String Iron_io__list(Iron_String dir_path) {
    io_begin();
    char *p = io_path_cstr(dir_path);
    if (!p) {
        io_error_from_errno(errno);
        return iron_string_from_cstr("", 0);
    }
    /* WINDOWS-TODO: opendir/readdir/closedir are POSIX. On Windows replace this block with
     * FindFirstFileA/FindNextFileA/FindClose from <windows.h>. WIN32_FIND_DATAA carries
     * the entry name in cFileName. */
    DIR *dir = opendir(p);
    int saved = errno;
    if (!dir) {
        io_error_at(p, saved, false);
        free(p);
        return iron_string_from_cstr("", 0);
    }
    free(p);

    size_t buf_cap = 1024;
    size_t buf_len = 0;
    char *buf = (char *)malloc(buf_cap);
    if (!buf) {
        closedir(dir);
        io_fail(IRON_ERR_IO_NO_MEMORY, 0);
        return iron_string_from_cstr("", 0);
    }
    buf[0] = '\0';

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        /* Skip . and .. */
        if (entry->d_name[0] == '.' &&
            (entry->d_name[1] == '\0' ||
             (entry->d_name[1] == '.' && entry->d_name[2] == '\0'))) {
            continue;
        }

        size_t name_len = strlen(entry->d_name);
        size_t needed = buf_len + name_len + 2; /* name + newline + null */
        if (needed > buf_cap) {
            buf_cap = needed * 2;
            char *new_buf = (char *)realloc(buf, buf_cap);
            if (!new_buf) {
                free(buf);
                closedir(dir);
                io_fail(IRON_ERR_IO_NO_MEMORY, 0);
                return iron_string_from_cstr("", 0);
            }
            buf = new_buf;
        }

        memcpy(buf + buf_len, entry->d_name, name_len);
        buf_len += name_len;
        buf[buf_len++] = '\n';
        buf[buf_len] = '\0';
    }
    closedir(dir);

    Iron_String result = iron_string_from_cstr(buf, buf_len);
    free(buf);
    return result;
}

/* ── Phase 39 additions ──────────────────────────────────────────────────── */

/* One line of standard input without its line ending (LF or CRLF), of any
 * length and with its bytes as read (a zero byte included). At the end of
 * the input there is no line: Iron_io__input_ended() then says so, and
 * IO.read_line() is null. A last line without a line ending is a line. */
#ifdef IRON_TASKS_VIRTUAL
static IronTaskSlot io_input_ended_slot;
#define io_input_ended (*(bool *)iron_task_slot(&io_input_ended_slot, sizeof(bool)))
#else
static _Thread_local bool io_input_ended = false;
#endif

Iron_String Iron_io__read_line(void) {
    io_input_ended = false;
    size_t cap = 256, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) iron_oom_abort("iron_io.c:Iron_io__read_line");
    int c;
    while ((c = getchar()) != EOF && c != '\n') {
        if (len + 1 >= cap) {
            char *grown = (char *)realloc(buf, cap * 2);
            if (!grown) { free(buf); iron_oom_abort("iron_io.c:Iron_io__read_line"); }
            buf = grown;
            cap *= 2;
        }
        buf[len++] = (char)c;
    }
    if (c == EOF && len == 0) io_input_ended = true;
    if (len > 0 && buf[len - 1] == '\r') len--;
    Iron_String line = iron_string_from_cstr(buf, len);
    free(buf);
    return line;
}

bool Iron_io__input_ended(void) { return io_input_ended; }

/* Unbuffered whole-string writes to fd 1 / fd 2 (IO.write_stdout and
 * IO.write_stderr). stdout's stdio buffer is flushed first so output from
 * println and from these calls stays in program order. Returns 0, or the
 * kind of the failure (a closed or broken stream). */
static int64_t io_write_fd(int fd, Iron_String s) {
    io_begin();
    const char *data = iron_string_cstr(&s);
    size_t len = iron_string_byte_len(&s);
    fflush(stdout);
    size_t done = 0;
    while (done < len) {
#ifdef _WIN32
        size_t chunk = len - done > 0x7fffffff ? 0x7fffffff : len - done;
        int n = _write(fd, data + done, (unsigned int)chunk);
#else
        ssize_t n = write(fd, data + done, len - done);
#endif
        if (n < 0) {
#ifndef _WIN32
            if (errno == EINTR) continue;
#endif
            int saved = errno;
            int64_t code = iron_io_error_kind(saved);
            iron_io_error_set(code, saved, (int64_t)done);
            return code;
        }
        if (n == 0) {
            iron_io_error_set(IRON_ERR_IO_WRITE, 0, (int64_t)done);
            return IRON_ERR_IO_WRITE;
        }
        done += (size_t)n;
    }
    return 0;
}

int64_t Iron_io__write_stdout(Iron_String s) { return io_write_fd(1, s); }
int64_t Iron_io__write_stderr(Iron_String s) { return io_write_fd(2, s); }

/* The path helpers work on the bytes of the path (a zero byte is an
 * ordinary byte here, not the end), always with '/' as the separator. */
static ptrdiff_t io_last_slash(const char *p, size_t n) {
    for (size_t i = n; i > 0; i--) {
        if (p[i - 1] == '/') return (ptrdiff_t)(i - 1);
    }
    return -1;
}

Iron_String Iron_io_basename(Iron_String path) {
    const char *p = iron_string_cstr(&path);
    size_t n = iron_string_byte_len(&path);
    ptrdiff_t last = io_last_slash(p, n);
    size_t start = last < 0 ? 0 : (size_t)last + 1;
    return iron_string_from_cstr(p + start, n - start);
}

Iron_String Iron_io_dirname(Iron_String path) {
    const char *p = iron_string_cstr(&path);
    size_t n = iron_string_byte_len(&path);
    ptrdiff_t last = io_last_slash(p, n);
    if (last < 0) return iron_string_from_cstr(".", 1);
    if (last == 0) return iron_string_from_cstr("/", 1);
    return iron_string_from_cstr(p, (size_t)last);
}

Iron_String Iron_io_join_path(Iron_String a, Iron_String b) {
    /* Always forward slash — works on Windows too (locked decision). An
     * empty first part gives the second part unchanged: joining onto ""
     * must not turn a relative path into an absolute one. */
    const char *ap = iron_string_cstr(&a);
    const char *bp = iron_string_cstr(&b);
    size_t alen = iron_string_byte_len(&a);
    size_t blen = iron_string_byte_len(&b);
    if (alen == 0) return iron_string_from_cstr(bp, blen);
    /* Strip trailing slash(es) from a */
    while (alen > 0 && ap[alen - 1] == '/') alen--;
    size_t total = alen + 1 + blen + 1;
    char *buf = (char *)malloc(total);
    if (!buf) return iron_string_from_cstr("", 0);
    memcpy(buf, ap, alen);
    buf[alen] = '/';
    memcpy(buf + alen + 1, bp, blen);
    buf[alen + 1 + blen] = '\0';
    Iron_String result = iron_string_from_cstr(buf, alen + 1 + blen);
    free(buf);
    return result;
}

Iron_String Iron_io_extension(Iron_String path) {
    /* Returns extension WITHOUT the leading dot: "file.iron" -> "iron" */
    const char *p = iron_string_cstr(&path);
    size_t n = iron_string_byte_len(&path);
    ptrdiff_t last = io_last_slash(p, n);
    size_t base = last < 0 ? 0 : (size_t)last + 1;
    size_t dot = n;
    for (size_t i = n; i > base; i--) {
        if (p[i - 1] == '.') { dot = i - 1; break; }
    }
    /* No dot, or dot is the first char of filename (e.g. ".gitignore") */
    if (dot == n || dot == base) return iron_string_from_cstr("", 0);
    return iron_string_from_cstr(p + dot + 1, n - dot - 1);
}

bool Iron_io_is_dir(Iron_String path) {
    char *p = io_path_cstr(path);
    if (!p) return false;
    struct stat st;
    bool dir = stat(p, &st) == 0 && S_ISDIR(st.st_mode);
    free(p);
    return dir;
}

/* The lines of the file, without their line endings (LF or CRLF). An
 * empty list with a file error set when the file cannot be read. */
Iron_List_Iron_String Iron_io__read_lines(Iron_String path) {
    io_begin();
    Iron_List_Iron_String lines = Iron_List_Iron_String_create();
    IoRead res = io_read_bounded(path, INT64_MAX);
    if (res.error != 0) {
        iron_string_release(&res.data);
        return lines;
    }
    const char *start = iron_string_cstr(&res.data);
    const char *end = start + iron_string_byte_len(&res.data);
    while (start < end) {
        const char *lf = memchr(start, '\n', (size_t)(end - start));
        const char *line_end = lf ? lf : end;
        if (lf && lf > start && lf[-1] == '\r') line_end--;
        Iron_List_Iron_String_push(&lines, iron_string_from_cstr(start, (size_t)(line_end - start)));
        if (!lf) break;
        start = lf + 1;
    }
    iron_string_release(&res.data);
    return lines;
}

/* ── Bounded, binary-safe file API ─────────────────────────────────────── */

static IoRead io_read_error(int64_t code) {
    io_fail(code, 0);
    IoRead out;
    out.data = iron_string_from_cstr("", 0);
    out.error = code;
    return out;
}

static IoWrite io_write_result(int64_t bytes, int64_t code) {
    if (code != 0) io_fail(code, bytes);
    IoWrite out;
    out.bytes = bytes;
    out.error = code;
    return out;
}

/* A write that stopped after `bytes` with the system's error `saved` (0
 * when the system named none): a full disk is its own kind, and the count
 * is kept either way. */
static IoWrite io_write_failed(int64_t bytes, int saved) {
    int64_t code = saved != 0 ? iron_io_error_kind(saved) : IRON_ERR_IO_WRITE;
    if (code == IRON_ERR_IO_OTHER) code = IRON_ERR_IO_WRITE;
    iron_io_error_set(code, saved, bytes);
    IoWrite out;
    out.bytes = bytes;
    out.error = code;
    return out;
}

/* A read that the system stopped. */
static IoRead io_read_failed(int saved) {
    iron_io_error_set(IRON_ERR_IO_READ, saved, 0);
    IoRead out;
    out.data = iron_string_from_cstr("", 0);
    out.error = IRON_ERR_IO_READ;
    return out;
}

static int io_path_copy(Iron_String path, char **output) {
    size_t length = iron_string_byte_len(&path);
    const char *bytes = iron_string_cstr(&path);
    if (length == 0 || memchr(bytes, '\0', length) != NULL) return 0;
    char *copy = (char *)malloc(length + 1);
    if (!copy) return -1;
    memcpy(copy, bytes, length);
    copy[length] = '\0';
    *output = copy;
    return 1;
}

/* The most bytes one String holds: its length is a 32-bit field, and the
 * runtime refuses to make a longer one (iron_string.c). */
#define IO_STRING_MAX_BYTES ((uint64_t)UINT32_MAX - 1)

/* Read an open file to its end into a String, failing with TOO_LARGE past
 * max_bytes. Closes the file. With `partial` (IO.read_range) max_bytes is
 * not a limit the file must respect but the size of the piece: the read
 * stops there and what follows is left unread.
 *
 * `expected` is the size the system reports, and only a first guess: a
 * /proc or /sys file is a regular file of size 0 with contents, a pipe has
 * no size, and a file may grow or be cut short by another process while it
 * is read. So the file is always read until a read returns nothing, and
 * the result is what was read. When the guess is right (the usual case)
 * the bytes are read once, straight into the String's own storage: a file
 * is never held twice in memory. */
static IoRead io_read_to_end(FILE *file, int64_t max_bytes,
                              uint64_t expected, bool partial) {
    uint64_t limit = (uint64_t)max_bytes;
    if (limit > IO_STRING_MAX_BYTES) limit = IO_STRING_MAX_BYTES;
    if (expected > limit) {
        if (!partial) {
            fclose(file);
            io_fail(IRON_ERR_IO_TOO_LARGE, (int64_t)limit);
            return io_read_error(IRON_ERR_IO_TOO_LARGE);
        }
        expected = limit;
    }

    Iron_String text;
    char *bytes = NULL;
    size_t cap = (size_t)expected;
    size_t length = 0;
    iron_string_alloc_bytes(&text, cap, &bytes);
    while (length < cap) {
        size_t got = fread(bytes + length, 1, cap - length, file);
        if (got == 0) break;
        length += got;
    }
    int failed = ferror(file);
    int saved = failed ? errno : 0;
    if (!failed && length == cap && !(partial && (uint64_t)length >= limit)) {
        /* The String is full. Usually this is the end of the file; if more
         * follows (the size was unknown, or the file grew), the rest is
         * collected in a buffer that doubles and joined at the end. A
         * piece never takes more than `limit` bytes in all. */
        uint8_t *more = NULL;
        size_t more_cap = 0, more_len = 0;
        int too_large = 0, no_memory = 0;
        for (;;) {
            if (more_len == more_cap) {
                size_t grown_cap = more_cap ? more_cap * 2 : 4096;
                uint8_t *grown = (uint8_t *)realloc(more, grown_cap);
                if (!grown) { no_memory = 1; break; }
                more = grown;
                more_cap = grown_cap;
            }
            size_t room = more_cap - more_len;
            if (partial) {
                uint64_t left = limit - (uint64_t)length - (uint64_t)more_len;
                if (left == 0) break;
                if ((uint64_t)room > left) room = (size_t)left;
            }
            size_t got = fread(more + more_len, 1, room, file);
            if (got == 0) break;
            more_len += got;
            if ((uint64_t)length + (uint64_t)more_len > limit) { too_large = 1; break; }
        }
        failed = ferror(file);
        if (failed) saved = errno;
        if (too_large || no_memory || failed) {
            free(more);
            iron_string_release(&text);
            fclose(file);
            if (too_large) io_fail(IRON_ERR_IO_TOO_LARGE, (int64_t)limit);
            if (!too_large && !no_memory) return io_read_failed(saved);
            return io_read_error(too_large ? IRON_ERR_IO_TOO_LARGE : IRON_ERR_IO_NO_MEMORY);
        }
        if (more_len > 0) {
            Iron_String whole;
            char *whole_bytes = NULL;
            iron_string_alloc_bytes(&whole, length + more_len, &whole_bytes);
            memcpy(whole_bytes, bytes, length);
            memcpy(whole_bytes + length, more, more_len);
            iron_string_release(&text);
            text = whole;
            length += more_len;
        }
        free(more);
    }
    if (fclose(file) != 0 && !failed) {
        failed = 1;
        saved = errno;
    }
    if (failed) {
        iron_string_release(&text);
        return io_read_failed(saved);
    }
    iron_string_seal_bytes(&text, length);
    IoRead out;
    out.data = text;
    out.error = 0;
    return out;
}

/* Opens `path` for reading, unbuffered: the common part of a whole read
 * and of a ranged one. On success returns 0 with *file open and *size the
 * size the system reports for a regular file (0 when it reports none),
 * *regular whether it is one. On failure returns the kind, with the
 * thread's file error set. */
static int64_t io_open_for_read(Iron_String path, FILE **file, uint64_t *size,
                                bool *regular) {
    char *path_text = NULL;
    int path_status = io_path_copy(path, &path_text);
    if (path_status <= 0) {
        int64_t code = path_status < 0 ? IRON_ERR_IO_NO_MEMORY
                                       : IRON_ERR_IO_INVALID_ARGUMENT;
        io_fail(code, 0);
        return code;
    }
    FILE *opened_file = fopen(path_text, "rb");
    if (!opened_file) {
        int64_t code = io_error_at(path_text, errno, true);
        free(path_text);
        return code;
    }
    free(path_text);
    /* stdio's buffer would be a second copy of every byte on its way. */
    setvbuf(opened_file, NULL, _IONBF, 0);
    /* fopen succeeds on a directory on POSIX systems; reading it is an
     * error of its own. The reported size is used only to size the first
     * read (and to refuse a file known to be over the limit before any
     * memory is taken): the 64-bit size where the platform's plain stat
     * has a 32-bit one. */
    *size = 0;
    *regular = false;
#ifdef _WIN32
    struct _stat64 opened;
    if (_fstat64(_fileno(opened_file), &opened) == 0) {
#else
    struct stat opened;
    if (fstat(fileno(opened_file), &opened) == 0) {
#endif
        if (S_ISDIR(opened.st_mode)) {
            fclose(opened_file);
            io_fail(IRON_ERR_IO_IS_DIRECTORY, 0);
            return IRON_ERR_IO_IS_DIRECTORY;
        }
        if (S_ISREG(opened.st_mode)) {
            *regular = true;
            if (opened.st_size > 0) *size = (uint64_t)opened.st_size;
        }
    }
    *file = opened_file;
    return 0;
}

static IoRead io_read_bounded(Iron_String path, int64_t max_bytes) {
    /* A negative limit lets nothing through; one past what the platform
     * can address is no limit beyond the String's own. */
    if (max_bytes < 0) max_bytes = 0;
    if ((uint64_t)max_bytes > (uint64_t)(SIZE_MAX - 1)) max_bytes = (int64_t)IO_STRING_MAX_BYTES;
    FILE *file = NULL;
    uint64_t expected = 0;
    bool regular = false;
    int64_t code = io_open_for_read(path, &file, &expected, &regular);
    if (code != 0) return io_read_error(code);
    return io_read_to_end(file, max_bytes, expected, false);
}

/* IO.read_range: up to max_bytes bytes of the file from byte `offset` on.
 * Fewer when the file ends first, none ("" with no error) at or past its
 * end. The call opens, positions, reads and closes, so nothing is kept
 * between two calls and a program walks a file of any size by asking for
 * one piece after another (#1851).
 *
 * A negative offset or size is the caller's mistake and stops the program:
 * as a size of 0 it would read as the end of the file. A file that cannot
 * be positioned (a pipe) with an offset above 0 is the system's error
 * (ESPIPE), kept with its number. */
Iron_String Iron_io__read_range(Iron_String path, int64_t offset, int64_t max_bytes) {
    io_begin();
    if (offset < 0) iron_panic_read_range("offset", offset);
    if (max_bytes < 0) iron_panic_read_range("max_bytes", max_bytes);
    /* No file has a byte past the largest offset, and the system refuses
     * a read that would reach beyond it instead of finding nothing. */
    if (max_bytes > INT64_MAX - offset) max_bytes = INT64_MAX - offset;
    FILE *file = NULL;
    uint64_t size = 0;
    bool regular = false;
    int64_t code = io_open_for_read(path, &file, &size, &regular);
    if (code != 0) return io_read_error(code).data;
    if (offset > 0) {
        int moved;
#ifdef _WIN32
        /* (`long long`, which is what `__int64` is: the keyword itself is an
         * extension token, an error under -Wpedantic -Werror, #2250.) */
        moved = _fseeki64(file, (long long)offset, SEEK_SET);
#else
        if ((int64_t)(off_t)offset != offset) {
            /* A platform whose file offsets are narrower than Int. */
            moved = -1;
            errno = EOVERFLOW;
        } else {
            moved = fseeko(file, (off_t)offset, SEEK_SET);
        }
#endif
        if (moved != 0) {
            int saved = errno;
            fclose(file);
            /* An offset beyond the largest file the file system can hold
             * is refused (EINVAL) instead of being placed: it is past the
             * end of any file there, as an offset the system accepts and
             * finds nothing at. */
            if (regular && (saved == EINVAL || saved == EOVERFLOW || saved == EFBIG)) {
                return iron_string_from_cstr("", 0);
            }
            iron_io_error_set(IRON_ERR_IO_SEEK, saved, 0);
            return iron_string_from_cstr("", 0);
        }
    }
    uint64_t expected = size > (uint64_t)offset ? size - (uint64_t)offset : 0;
    return io_read_to_end(file, max_bytes, expected, true).data;
}

/* The whole file, read to its end; "" with a file error set when it
 * cannot be read or holds more than max_bytes. */
Iron_String Iron_io__read(Iron_String path, int64_t max_bytes) {
    io_begin();
    return io_read_bounded(path, max_bytes).data;
}

static IoWrite io_write_string(Iron_String path, Iron_String content,
                                const char *mode) {
    char *path_text = NULL;
    int path_status = io_path_copy(path, &path_text);
    if (path_status <= 0) {
        return io_write_result(0, path_status < 0 ? IRON_ERR_IO_NO_MEMORY
                                                  : IRON_ERR_IO_INVALID_ARGUMENT);
    }
    FILE *file = fopen(path_text, mode);
    if (!file) {
        int64_t code = io_error_at(path_text, errno, true);
        free(path_text);
        return io_write_result(0, code);
    }
    free(path_text);
    /* The content is written in one piece, so stdio's buffer would only
     * copy it; without the buffer `written` is also what reached the
     * file when a write fails part of the way (a full disk). */
    setvbuf(file, NULL, _IONBF, 0);
    const uint8_t *data = (const uint8_t *)iron_string_cstr(&content);
    size_t length = iron_string_byte_len(&content);
    size_t written = 0;
    int failed = 0, saved = 0;
    while (written < length) {
        errno = 0;
        size_t count = fwrite(data + written, 1, length - written, file);
        if (count == 0) { failed = 1; saved = errno; break; }
        written += count;
    }
    if (!failed && (ferror(file) || fflush(file) != 0)) { failed = 1; saved = errno; }
    if (fclose(file) != 0 && !failed) { failed = 1; saved = errno; }
    if (failed) return io_write_failed((int64_t)written, saved);
    return io_write_result((int64_t)written, 0);
}

/* Replace the file's contents with `content`, or add it at the end.
 * Returns 0, or the kind of the failure. */
int64_t Iron_io__write(Iron_String path, Iron_String content) {
    io_begin();
    return io_write_string(path, content, "wb").error;
}

int64_t Iron_io__append(Iron_String path, Iron_String content) {
    io_begin();
    return io_write_string(path, content, "ab").error;
}

/* What the system knows about the path. A path that does not exist is not
 * a failure: `exists` is false. */
Iron_FileInfo Iron_io__info(Iron_String path) {
    io_begin();
    Iron_FileInfo out;
    memset(&out, 0, sizeof(out));
    char *path_text = NULL;
    int path_status = io_path_copy(path, &path_text);
    if (path_status <= 0) {
        io_fail(path_status < 0 ? IRON_ERR_IO_NO_MEMORY : IRON_ERR_IO_INVALID_ARGUMENT, 0);
        return out;
    }
    struct stat status;
    if (stat(path_text, &status) != 0) {
        int saved_error = errno;
        /* A path that goes through a file is a failure on every platform
         * (Windows reports it as ENOENT too). */
        int64_t kind = iron_io_error_kind_at(path_text, &saved_error, false);
        free(path_text);
        if (kind == IRON_ERR_IO_NOT_FOUND) return out;
        iron_io_error_set(kind, saved_error, 0);
        return out;
    }
    free(path_text);
    out.exists = true;
    out.is_file = S_ISREG(status.st_mode);
    out.is_dir = S_ISDIR(status.st_mode);
    out.size = out.is_file ? (int64_t)status.st_size : 0;
    out.modified_unix = (int64_t)status.st_mtime;
    return out;
}

/* Whether two paths that both exist name the same file. On Windows stat()
 * reports st_ino as 0 for every file, so dev/ino would call any two files
 * on one drive the same; the volume serial and file index are the
 * identity there. */
static bool io_same_file(const char *a, const char *b,
                         const struct stat *a_info, const struct stat *b_info) {
#ifndef _WIN32
    (void)a;
    (void)b;
    return a_info->st_dev == b_info->st_dev && a_info->st_ino == b_info->st_ino;
#else
    (void)a_info;
    (void)b_info;
    bool same = false;
    HANDLE ha = CreateFileA(a, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    HANDLE hb = CreateFileA(b, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    BY_HANDLE_FILE_INFORMATION ia, ib;
    if (ha != INVALID_HANDLE_VALUE && hb != INVALID_HANDLE_VALUE &&
        GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib)) {
        same = ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
               ia.nFileIndexHigh == ib.nFileIndexHigh &&
               ia.nFileIndexLow == ib.nFileIndexLow;
    }
    if (ha != INVALID_HANDLE_VALUE) CloseHandle(ha);
    if (hb != INVALID_HANDLE_VALUE) CloseHandle(hb);
    return same;
#endif
}

static IoWrite io_copy(Iron_String source, Iron_String destination, bool overwrite) {
    char *source_text = NULL;
    char *destination_text = NULL;
    int source_status = io_path_copy(source, &source_text);
    int destination_status = io_path_copy(destination, &destination_text);
    if (source_status <= 0 || destination_status <= 0) {
        free(source_text);
        free(destination_text);
        io_on_destination = source_status > 0;
        return io_write_result(0,
            source_status < 0 || destination_status < 0
                ? IRON_ERR_IO_NO_MEMORY : IRON_ERR_IO_INVALID_ARGUMENT);
    }
    struct stat source_info;
    if (stat(source_text, &source_info) != 0) {
        int64_t code = io_error_at(source_text, errno, false);
        free(source_text);
        free(destination_text);
        return io_write_result(0, code);
    }
    if (!S_ISREG(source_info.st_mode)) {
        free(source_text);
        free(destination_text);
        return io_write_result(0, S_ISDIR(source_info.st_mode)
            ? IRON_ERR_IO_IS_DIRECTORY : IRON_ERR_IO_INVALID_ARGUMENT);
    }
    struct stat destination_info;
    if (stat(destination_text, &destination_info) == 0) {
        if (io_same_file(source_text, destination_text,
                         &source_info, &destination_info)) {
            free(source_text);
            free(destination_text);
            io_on_destination = true;
            return io_write_result(0, IRON_ERR_IO_INVALID_ARGUMENT);
        }
        if (!overwrite) {
            free(source_text);
            free(destination_text);
            io_on_destination = true;
            return io_write_result(0, IRON_ERR_IO_ALREADY_EXISTS);
        }
    }
    FILE *input = fopen(source_text, "rb");
    if (!input) {
        int64_t code = io_error_at(source_text, errno, true);
        free(source_text);
        free(destination_text);
        return io_write_result(0, code);
    }
    FILE *output = fopen(destination_text, overwrite ? "wb" : "wbx");
    if (!output) {
        int64_t code = io_error_at(destination_text, errno, true);
        io_on_destination = true;
        fclose(input);
        free(source_text);
        free(destination_text);
        return io_write_result(0, code);
    }
    uint8_t buffer[64 * 1024];
    int64_t total = 0;
    int failed = 0, saved = 0, read_failed = 0;
    for (;;) {
        errno = 0;
        size_t received = fread(buffer, 1, sizeof(buffer), input);
        if (received == 0) {
            if (ferror(input)) { failed = 1; read_failed = 1; saved = errno; }
            break;
        }
        size_t written = 0;
        while (written < received) {
            errno = 0;
            size_t count = fwrite(buffer + written, 1, received - written, output);
            if (count == 0) { failed = 1; saved = errno; break; }
            written += count;
            total += (int64_t)count;
        }
        if (failed) break;
    }
    if (fflush(output) != 0 && !failed) { failed = 1; saved = errno; }
    if (fclose(input) != 0 && !failed) { failed = 1; read_failed = 1; saved = errno; }
    if (fclose(output) != 0 && !failed) { failed = 1; saved = errno; }
    if (failed) remove(destination_text);
    free(source_text);
    free(destination_text);
    if (failed && read_failed) {
        iron_io_error_set(IRON_ERR_IO_READ, saved, 0);
        return (IoWrite){ total, IRON_ERR_IO_READ };
    }
    if (failed) {
        /* The destination was removed: nothing of the copy is left. */
        io_on_destination = true;
        return io_write_failed(0, saved);
    }
    return io_write_result(total, 0);
}

/* Copies the file; returns the bytes copied, with a file error set on
 * failure (the destination is then removed). */
int64_t Iron_io__copy(Iron_String source, Iron_String destination, bool overwrite) {
    io_begin();
    return io_copy(source, destination, overwrite).bytes;
}

static IoWrite io_move(Iron_String source, Iron_String destination, bool overwrite) {
    char *source_text = NULL;
    char *destination_text = NULL;
    int source_status = io_path_copy(source, &source_text);
    int destination_status = io_path_copy(destination, &destination_text);
    if (source_status <= 0 || destination_status <= 0) {
        free(source_text);
        free(destination_text);
        io_on_destination = source_status > 0;
        return io_write_result(0,
            source_status < 0 || destination_status < 0
                ? IRON_ERR_IO_NO_MEMORY : IRON_ERR_IO_INVALID_ARGUMENT);
    }
    struct stat source_info;
    if (stat(source_text, &source_info) != 0) {
        int64_t code = io_error_at(source_text, errno, false);
        free(source_text);
        free(destination_text);
        return io_write_result(0, code);
    }
    if (!S_ISREG(source_info.st_mode)) {
        free(source_text);
        free(destination_text);
        return io_write_result(0, IRON_ERR_IO_IS_DIRECTORY);
    }
    struct stat destination_info;
    if (stat(destination_text, &destination_info) == 0) {
        if (io_same_file(source_text, destination_text,
                         &source_info, &destination_info)) {
            free(source_text);
            free(destination_text);
            io_on_destination = true;
            return io_write_result(0, IRON_ERR_IO_INVALID_ARGUMENT);
        }
        if (!overwrite) {
            free(source_text);
            free(destination_text);
            io_on_destination = true;
            return io_write_result(0, IRON_ERR_IO_ALREADY_EXISTS);
        }
    }
#ifndef _WIN32
    /* POSIX rename(2) always replaces an existing destination.  For the
     * no-overwrite contract, link(2) is the portable atomic create-if-absent
     * primitive: either our source inode becomes the destination, or a racing
     * creator wins and link reports EEXIST.  Unlinking the old name completes
     * the move without opening a stat/rename race. */
    int move_result = overwrite
        ? rename(source_text, destination_text)
        : link(source_text, destination_text);
    if (move_result == 0) {
        if (!overwrite && unlink(source_text) != 0) {
            /* Both names still refer to the same inode.  Do not remove the
             * successfully committed destination: callers can safely retry
             * cleanup of the source and no data has been lost. */
            free(source_text);
            free(destination_text);
            return io_write_result((int64_t)source_info.st_size,
                                   IRON_ERR_IO_WRITE);
        }
        int64_t size = (int64_t)source_info.st_size;
        free(source_text);
        free(destination_text);
        return io_write_result(size, 0);
    }
    int rename_error = errno;
#ifdef EXDEV
    if (rename_error == EXDEV) {
        if (overwrite) {
            free(source_text);
            free(destination_text);
            IoWrite copied = io_copy(source, destination, true);
            if (copied.error != 0) return copied;
            char *source_again = NULL;
            if (io_path_copy(source, &source_again) <= 0 ||
                remove(source_again) != 0) {
                free(source_again);
                return io_write_result(copied.bytes, IRON_ERR_IO_WRITE);
            }
            free(source_again);
            return copied;
        }

        /* A cross-device no-overwrite move must not expose a partial target or
         * let a racing creator be replaced.  Copy to an exclusive temporary
         * file in the destination filesystem, flush it, then atomically link
         * that complete file into the requested name. */
        size_t destination_length = strlen(destination_text);
        static const char suffix[] = ".iron-move-XXXXXX";
        char *temporary = (char *)malloc(destination_length + sizeof(suffix));
        if (!temporary) {
            free(source_text);
            free(destination_text);
            return io_write_result(0, IRON_ERR_IO_NO_MEMORY);
        }
        memcpy(temporary, destination_text, destination_length);
        memcpy(temporary + destination_length, suffix, sizeof(suffix));
        int temporary_fd = mkstemp(temporary);
        if (temporary_fd < 0) {
            int temporary_error = errno;
            free(temporary);
            free(source_text);
            free(destination_text);
            io_on_destination = true;
            return io_write_result(0, io_error_from_errno(temporary_error));
        }
        (void)fchmod(temporary_fd, source_info.st_mode & 0777);
        FILE *input = fopen(source_text, "rb");
        FILE *output = fdopen(temporary_fd, "wb");
        int64_t total = 0;
        int failed = !input || !output;
        if (!output) close(temporary_fd);
        uint8_t buffer[64 * 1024];
        while (!failed) {
            size_t received = fread(buffer, 1, sizeof(buffer), input);
            if (received == 0) {
                if (ferror(input)) failed = 1;
                break;
            }
            size_t written = 0;
            while (written < received) {
                size_t count = fwrite(buffer + written, 1,
                                      received - written, output);
                if (count == 0) { failed = 1; break; }
                written += count;
                total += (int64_t)count;
            }
        }
        if (output && (fflush(output) != 0 || fsync(fileno(output)) != 0)) {
            failed = 1;
        }
        if (input && fclose(input) != 0) failed = 1;
        if (output && fclose(output) != 0) failed = 1;
        if (failed) {
            unlink(temporary);
            free(temporary);
            free(source_text);
            free(destination_text);
            return io_write_result(total, IRON_ERR_IO_WRITE);
        }
        if (link(temporary, destination_text) != 0) {
            int commit_error = errno;
            unlink(temporary);
            free(temporary);
            free(source_text);
            free(destination_text);
            io_on_destination = true;
            return io_write_result(0, io_error_from_errno(commit_error));
        }
        unlink(temporary);
        free(temporary);
        if (unlink(source_text) != 0) {
            free(source_text);
            free(destination_text);
            return io_write_result(total, IRON_ERR_IO_WRITE);
        }
        free(source_text);
        free(destination_text);
        return io_write_result(total, 0);
    }
#endif
    free(source_text);
    free(destination_text);
    /* The source was there a moment ago: what the system refused is the
     * destination (its directory is missing, it cannot be written). */
    io_on_destination = true;
    return io_write_result(0, io_error_from_errno(rename_error));
#else
    /* MoveFileEx without MOVEFILE_REPLACE_EXISTING is Windows' atomic
     * no-replace primitive.  MOVEFILE_COPY_ALLOWED supplies the cross-volume
     * fallback while retaining the same destination-exists contract. */
    DWORD flags = MOVEFILE_COPY_ALLOWED;
    if (overwrite) flags |= MOVEFILE_REPLACE_EXISTING;
    if (MoveFileExA(source_text, destination_text, flags)) {
        int64_t size = (int64_t)source_info.st_size;
        free(source_text);
        free(destination_text);
        return io_write_result(size, 0);
    }
    DWORD move_error = GetLastError();
    /* As on POSIX: the source was there a moment ago, so what the system
     * refused is the destination, and the failure has the kind and the
     * number rename would have given it. */
    io_on_destination = true;
    int move_errno = 0;
    switch (move_error) {
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:       move_errno = EEXIST; break;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:    move_errno = ENOENT; break;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION: move_errno = EACCES; break;
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:  move_errno = ENOSPC; break;
        default: break;
    }
    int64_t move_code = move_errno != 0
        ? io_error_at(destination_text, move_errno, false) : IRON_ERR_IO_OTHER;
    free(source_text);
    free(destination_text);
    return io_write_result(0, move_code);
#endif
}

/* Moves the file; returns 0, or the kind of the failure. */
int64_t Iron_io__move(Iron_String source, Iron_String destination, bool overwrite) {
    io_begin();
    return io_move(source, destination, overwrite).error;
}
