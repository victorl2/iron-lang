#if defined(__linux__) && !defined(_GNU_SOURCE)
  #define _GNU_SOURCE 1   /* O_TMPFILE, for the clone of MappedFile.snapshot */
#endif
#include "iron_io.h"
#include "runtime/iron_errors.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdatomic.h>
#include "util/os.h"   /* dirent, mkdir, access on every platform */

/* The functions of this file that go to the disk or wait for input. */
#ifndef IRON_TASKS_VIRTUAL
#define IRON_MAY_BLOCK
#endif
#ifndef _WIN32
  #include <fcntl.h>
#endif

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
    IRON_MAY_BLOCK
    char *p = io_path_cstr(path);
    if (!p) return false;
    struct stat st;
    bool exists = stat(p, &st) == 0;
    free(p);
    return exists;
}

static bool io_slash(char c) {
#ifdef _WIN32
    if (c == '\\') return true;
#endif
    return c == '/';
}

static int io_mkdir(const char *path, bool parent) {
    if (mkdir(path, 0755) == 0) return 0;
    int error = errno;
    if (error == EEXIST) {
        struct stat st;
        if (stat(path, &st) == 0) {
            if (S_ISDIR(st.st_mode)) return 0;
            if (parent) return ENOTDIR;
        }
    }
    return error;
}

/* Try the path first. Creating a directory in a writable child does not
 * need permission to create all of its ancestors. */
int64_t Iron_io__make_dir(Iron_String path, bool parents) {
    io_begin();
    IRON_MAY_BLOCK
    char *p = io_path_cstr(path);
    if (!p) return io_error_from_errno(errno);
    int error = io_mkdir(p, false);
    if (parents && error == ENOENT) {
        char *start = p;
#ifdef _WIN32
        if (start[1] == ':') start += 2;
        else if (io_slash(start[0]) && io_slash(start[1])) {
            /* The server and share of a UNC path already exist. */
            start += 2;
            for (int i = 0; i < 2 && *start; i++) {
                while (*start && !io_slash(*start)) start++;
                if (*start) start++;
            }
        }
#endif
        error = 0;
        for (char *s = start; *s; s++) {
            if (!io_slash(*s) || s == start || io_slash(s[-1])) continue;
            char sep = *s;
            *s = 0;
            error = io_mkdir(p, true);
            *s = sep;
            if (error) break;
        }
        if (!error) error = io_mkdir(p, false);
    }
    int64_t code = error ? io_error_at(p, error, false) : 0;
    free(p);
    return code;
}

/* Removes the file, or the empty directory. */
int64_t Iron_io__remove(Iron_String path) {
    io_begin();
    IRON_MAY_BLOCK
    char *p = io_path_cstr(path);
    if (!p) return io_error_from_errno(errno);
    int result = remove(p);
    int saved = errno;
#ifdef _WIN32
    /* The CRT remove() only unlinks files. POSIX remove() also removes
     * empty directories, which IO.remove has always supported. */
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

static bool io_dot(const char *name) {
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

/* A name is one String, even when it includes a line break. Leave the
 * directory error in place until the Iron wrapper has read it. */
Iron_List_Iron_String Iron_io__list(Iron_String path) {
    io_begin();
    IRON_MAY_BLOCK
    Iron_List_Iron_String names = Iron_List_Iron_String_create();
    char *p = io_path_cstr(path);
    if (!p) {
        io_error_from_errno(errno);
        return names;
    }
    DIR *dir = opendir(p);
    if (!dir) {
        io_error_at(p, errno, false);
    } else {
        int error;
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(dir);
            if (!entry) { error = errno; break; }
            const char *name = entry->d_name;
            if (!io_dot(name))
                Iron_List_Iron_String_push(&names, iron_string_from_cstr(name, strlen(name)));
        }
        if (closedir(dir) != 0 && !error) error = errno;
        if (error) io_error_at(p, error, false);
    }
    free(p);
    return names;
}

#ifndef _WIN32
/* Keep each parent open. The child's name lives in the parent's readdir
 * buffer until the next entry. Never follow a link during the walk, even
 * if a directory is replaced between the lookup and the open. */
typedef struct IoTree {
    struct IoTree *parent;
    DIR *dir;
    const char *name;
    struct stat info;
} IoTree;

static int io_remove_tree(const char *path) {
    IoTree *top = NULL;
    const char *name = path;
    int error = 0;
    for (;;) {
        if (name) {
            int parent = top ? dirfd(top->dir) : AT_FDCWD;
            struct stat info;
            if (fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW) != 0) { error = errno; break; }
            if (!S_ISDIR(info.st_mode)) {
                if (!top) return ENOTDIR;
                if (unlinkat(parent, name, 0) != 0) { error = errno; break; }
            } else {
                int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                if (fd < 0) { error = errno; break; }
                struct stat actual;
                if (fstat(fd, &actual) != 0) error = errno;
                else if (info.st_dev != actual.st_dev || info.st_ino != actual.st_ino) error = EBUSY;
                DIR *dir = error ? NULL : fdopendir(fd);
                if (!dir) {
                    if (!error) error = errno;
                    close(fd);
                    break;
                }
                IoTree *frame = malloc(sizeof(*frame));
                if (!frame) { closedir(dir); error = ENOMEM; break; }
                *frame = (IoTree){top, dir, name, info};
                top = frame;
            }
            name = NULL;
        }
        errno = 0;
        struct dirent *entry = readdir(top->dir);
        if (entry) {
            if (!io_dot(entry->d_name)) name = entry->d_name;
            continue;
        }
        if (errno) { error = errno; break; }
        IoTree *done = top;
        top = top->parent;
        int parent = top ? dirfd(top->dir) : AT_FDCWD;
        struct stat now;
        if (fstatat(parent, done->name, &now, AT_SYMLINK_NOFOLLOW) != 0) error = errno;
        else if (now.st_dev != done->info.st_dev || now.st_ino != done->info.st_ino) error = EBUSY;
        if (closedir(done->dir) != 0 && !error) error = errno;
        if (!error && unlinkat(parent, done->name, AT_REMOVEDIR) != 0) error = errno;
        free(done);
        if (!top || error) break;
    }
    while (top) {
        IoTree *parent = top->parent;
        closedir(top->dir);
        free(top);
        top = parent;
    }
    return error;
}
#else
/* Hold the directory without sharing deletion during enumeration. Open
 * the reparse point itself. Junctions and directory links inside the tree
 * are removed as links, never enumerated. */
static int io_remove_tree(const char *path) {
    size_t n = strlen(path);
    if (n + 3 >= MAX_PATH) return ENAMETOOLONG;
    HANDLE h = CreateFileA(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_ACCESS_DENIED ? EACCES : ENOENT;
    BY_HANDLE_FILE_INFORMATION info;
    int error = 0;
    if (!GetFileInformationByHandle(h, &info)) error = EIO;
    else if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
             (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) error = ENOTDIR;
    DIR *dir = error ? NULL : opendir(path);
    if (!dir && !error) error = errno;
    while (!error) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { error = errno; break; }
        if (io_dot(entry->d_name)) continue;
        char child[MAX_PATH];
        if (snprintf(child, sizeof child, "%s\\%s", path, entry->d_name) >= MAX_PATH) {
            error = ENAMETOOLONG;
            break;
        }
        DWORD attrs = dir->data.dwFileAttributes;
        if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            if (remove(child) != 0) error = errno;
        } else if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
            if (rmdir(child) != 0) error = errno;
        } else error = io_remove_tree(child);
    }
    if (dir) closedir(dir);
    CloseHandle(h);
    if (!error && rmdir(path) != 0) error = errno;
    return error;
}
#endif

int64_t Iron_io__remove_dir_all(Iron_String path) {
    io_begin();
    IRON_MAY_BLOCK
    char *p = io_path_cstr(path);
    if (!p) return io_error_from_errno(errno);
    /* A trailing slash must not turn a link into its target. A root, "."
     * or ".." cannot itself be removed. Refuse it before visiting children. */
    size_t n = strlen(p);
    while (n && io_slash(p[n - 1])) p[--n] = 0;
    const char *leaf = p + n;
    while (leaf > p && !io_slash(leaf[-1])) leaf--;
    bool invalid = !*leaf || io_dot(leaf);
#ifdef _WIN32
    if (n && (p[n - 1] == ':' || p[n - 1] == '.' || p[n - 1] == ' ')) invalid = true;
    if (n >= 2 && io_slash(p[0]) && io_slash(p[1])) {
        const char *s = p + 2;
        while (*s && !io_slash(*s)) s++;
        if (s >= leaf - 1) invalid = true;
    }
#endif
    int error = invalid ? EINVAL : io_remove_tree(p);
    int64_t code = error ? io_error_at(p, error, false) : 0;
    free(p);
    return code;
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
    IRON_MAY_BLOCK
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
    IRON_MAY_BLOCK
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
    IRON_MAY_BLOCK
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
    IRON_MAY_BLOCK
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
    IRON_MAY_BLOCK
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
    IRON_MAY_BLOCK
    return io_write_string(path, content, "wb").error;
}

int64_t Iron_io__append(Iron_String path, Iron_String content) {
    io_begin();
    IRON_MAY_BLOCK
    return io_write_string(path, content, "ab").error;
}

/* What the system knows about the path. A path that does not exist is not
 * a failure: `exists` is false. */
Iron_FileInfo Iron_io__info(Iron_String path) {
    io_begin();
    IRON_MAY_BLOCK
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
    IRON_MAY_BLOCK
    return io_copy(source, destination, overwrite).bytes;
}

#ifdef _WIN32
/* The error number rename would have given for a failure of MoveFileEx, 0
 * for one that has none. */
static int io_move_errno(DWORD error) {
    switch (error) {
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:       return EEXIST;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:    return ENOENT;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION: return EACCES;
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:  return ENOSPC;
        default:                      return 0;
    }
}
#endif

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
    int move_errno = io_move_errno(move_error);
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
    IRON_MAY_BLOCK
    return io_move(source, destination, overwrite).error;
}

#include "iron_io_map.h"   /* MappedFile */

/* ── Durable replacement (#3269) ─────────────────────────────────────────
 *
 * IO.replace_file: a temporary file created exclusively in the directory of
 * the destination, written whole, synced, renamed over the destination, and
 * then the directory synced. The order is the guarantee: the new contents
 * are on the device before the name can lead to them, so whatever happens
 * the name leads to the old contents or to the new, whole. There is no copy
 * at any point: the temporary file is in the destination's own directory,
 * and a rename the system refuses there is a failure. */

/* What happened, as io.iron reads it. */
enum {
    IO_REPLACED = 0,        /* contents and directory entry are on the device */
    IO_REPLACED_ENTRY = 1,  /* replaced; the system has no sync for the entry */
    IO_NOT_REPLACED = 2,    /* failed before: the destination is as it was */
    IO_REPLACE_UNCERTAIN = 3 /* failed after: replaced, maybe not for good */
};

/* A failure of an operation on the temporary file: `done` bytes of it had
 * been written. Its number says nothing about the path, so only the kinds
 * that do not are kept (as fh_fail of iron_os.c). */
static int64_t io_replace_failed(int64_t outcome, int error, size_t done) {
    int64_t kind = iron_io_error_kind(error);
    if (kind != IRON_ERR_IO_PERMISSION && kind != IRON_ERR_IO_DISK_FULL) kind = IRON_ERR_IO_OTHER;
    iron_io_error_set(kind, error, (int64_t)done);
    return outcome;
}

/* A name no other replacement uses. That it is new is what O_EXCL checks;
 * the parts only make a second attempt rare. */
static void io_replace_name(char *into, size_t size) {
    static _Atomic unsigned int serial;
    snprintf(into, size, ".iron-replace-%lx-%llx-%x", (unsigned long)getpid(),
             (unsigned long long)time(NULL), atomic_fetch_add(&serial, 1u));
}

/* Writes all of `data`; 0, or the error number with the bytes written. */
static int io_replace_write(int fd, const char *data, size_t length, size_t *done) {
    *done = 0;
    while (*done < length) {
        size_t left = length - *done;
        if (left > (size_t)1 << 30) left = (size_t)1 << 30;
#ifdef _WIN32
        int put = _write(fd, data + *done, (unsigned int)left);
        if (put < 0) return errno;
#else
        ssize_t put = write(fd, data + *done, left);
        if (put < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
#endif
        /* Nothing taken and no error given: no room. */
        if (put == 0) return ENOSPC;
        *done += (size_t)put;
    }
    return 0;
}

#ifndef _WIN32

/* Returns once the device has what was written to `fd`, a file or a
 * directory; 0 or the error number. As FileHandle.sync, macOS is asked for
 * the drive's cache too, where the file system can. */
static int io_replace_sync(int fd) {
    int result;
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    do { result = fcntl(fd, F_FULLFSYNC); } while (result < 0 && errno == EINTR);
    if (result >= 0) return 0;
#endif
    do { result = fsync(fd); } while (result < 0 && errno == EINTR);
    return result < 0 ? errno : 0;
}

/* `path` is a C string this function may cut. */
static int64_t io_replace(char *path, const char *data, size_t length, bool durable) {
    char *slash = strrchr(path, '/');
    char *name = slash ? slash + 1 : path;
    const char *directory = ".";
    if (slash) {
        directory = slash == path ? "/" : path;
        *slash = '\0';
    }
    if (*name == '\0') {
        io_error_from_errno(EINVAL);
        return IO_NOT_REPLACED;
    }
    /* Opened first: a directory that cannot be opened cannot be synced
     * either, and that is known before anything is replaced. Everything
     * below is done relative to it, so in this one directory. */
    int folder = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (folder < 0) {
        io_error_from_errno(errno);
        return IO_NOT_REPLACED;
    }
    struct stat before;
    bool existed = fstatat(folder, name, &before, AT_SYMLINK_NOFOLLOW) == 0;
    if (!existed && errno != ENOENT) {
        io_error_from_errno(errno);
        close(folder);
        return IO_NOT_REPLACED;
    }
    if (existed && !S_ISREG(before.st_mode) && !S_ISLNK(before.st_mode)) {
        /* A directory, or a device, a pipe, a socket: not a file whose
         * contents are replaced. */
        io_error_from_errno(S_ISDIR(before.st_mode) ? EISDIR : EINVAL);
        close(folder);
        return IO_NOT_REPLACED;
    }
    bool keep_mode = existed && S_ISREG(before.st_mode);

    char temporary[80];
    int fd = -1;
    for (int attempt = 0; attempt < 100 && fd < 0; attempt++) {
        io_replace_name(temporary, sizeof temporary);
        /* Private until it has the permissions of the file it replaces. */
        fd = openat(folder, temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                    keep_mode ? 0600 : 0666);
        if (fd < 0 && errno != EEXIST && errno != EINTR) break;
    }
    if (fd < 0) {
        io_error_from_errno(errno);
        close(folder);
        return IO_NOT_REPLACED;
    }

    size_t done = 0;
    struct stat made;
    int error = 0;
    if (fstat(fd, &made) != 0) error = errno;
    if (error == 0 && keep_mode && fchmod(fd, before.st_mode & 0777) != 0) error = errno;
    if (error == 0) error = io_replace_write(fd, data, length, &done);
    if (error == 0) error = io_replace_sync(fd);
    /* (interrupted: the descriptor is given back all the same, and the
     * bytes are on the device) */
    if (close(fd) != 0 && error == 0 && errno != EINTR) error = errno;
    if (error != 0) {
        (void)unlinkat(folder, temporary, 0);
        close(folder);
        return io_replace_failed(IO_NOT_REPLACED, error, done);
    }

    if (renameat(folder, temporary, folder, name) != 0) {
        error = errno;
        /* A server can make the change and lose the answer. What the name
         * leads to now decides; if that cannot be told, it is uncertain. */
        struct stat after;
        bool found = fstatat(folder, name, &after, AT_SYMLINK_NOFOLLOW) == 0;
        bool unknown = !found && errno != ENOENT;
        bool replaced = found && after.st_dev == made.st_dev && after.st_ino == made.st_ino;
        (void)unlinkat(folder, temporary, 0);
        close(folder);
        if (replaced || unknown) return io_replace_failed(IO_REPLACE_UNCERTAIN, error, done);
        io_error_from_errno(error);
        return IO_NOT_REPLACED;
    }

    if (!durable) { close(folder); return IO_REPLACED_ENTRY; }
    error = io_replace_sync(folder);
    close(folder);
    if (error == 0) return IO_REPLACED;
    /* The file system has no such operation for a directory. */
    if (error == EINVAL || error == ENOTSUP || error == EOPNOTSUPP || error == ENOSYS)
        return IO_REPLACED_ENTRY;
    return io_replace_failed(IO_REPLACE_UNCERTAIN, error, done);
}

#else

/* Windows, from its documentation: FlushFileBuffers (_commit) writes the
 * file to the device; MoveFileEx with MOVEFILE_REPLACE_EXISTING replaces
 * the destination, and without MOVEFILE_COPY_ALLOWED it fails rather than
 * copy. MOVEFILE_WRITE_THROUGH asks it to return after the move is on the
 * disk, but the documentation promises that only for a move done as a copy
 * and a delete, and there is no call that syncs a directory: the entry is
 * never reported as synced. */
static int64_t io_replace(char *path, const char *data, size_t length, bool durable) {
    (void)durable;
    size_t prefix = strlen(path);
    while (prefix > 0 && path[prefix - 1] != '/' && path[prefix - 1] != '\\'
           && path[prefix - 1] != ':') prefix--;
    if (path[prefix] == '\0') {
        io_error_from_errno(EINVAL);
        return IO_NOT_REPLACED;
    }
    struct stat before;
    if (stat(path, &before) == 0 && !S_ISREG(before.st_mode)) {
        io_error_from_errno(S_ISDIR(before.st_mode) ? EISDIR : EINVAL);
        return IO_NOT_REPLACED;
    }
    char *temporary = (char *)malloc(prefix + 80);
    if (!temporary) {
        io_fail(IRON_ERR_IO_NO_MEMORY, 0);
        return IO_NOT_REPLACED;
    }
    memcpy(temporary, path, prefix);
    int fd = -1;
    for (int attempt = 0; attempt < 100 && fd < 0; attempt++) {
        io_replace_name(temporary + prefix, 80);
        fd = _open(temporary, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT,
                   _S_IREAD | _S_IWRITE);
        if (fd < 0 && errno != EEXIST) break;
    }
    if (fd < 0) {
        io_error_at(path, errno, false);
        free(temporary);
        return IO_NOT_REPLACED;
    }
    size_t done = 0;
    int error = io_replace_write(fd, data, length, &done);
    if (error == 0 && _commit(fd) != 0) error = errno;
    if (_close(fd) != 0 && error == 0) error = errno;
    if (error != 0) {
        (void)_unlink(temporary);
        free(temporary);
        return io_replace_failed(IO_NOT_REPLACED, error, done);
    }
    if (!MoveFileExA(temporary, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = io_move_errno(GetLastError());
        (void)_unlink(temporary);
        free(temporary);
        if (error != 0) io_error_at(path, error, false);
        else io_fail(IRON_ERR_IO_OTHER, 0);
        return IO_NOT_REPLACED;
    }
    free(temporary);
    return IO_REPLACED_ENTRY;
}

#endif

/* Replaces the file durably; what happened (the enum above), with a file
 * error set for the last two. */
int64_t Iron_io__replace(Iron_String path, Iron_String content, bool durable) {
    io_begin();
    IRON_MAY_BLOCK
    char *text = io_path_cstr(path);
    if (!text) {
        io_error_from_errno(errno);
        return IO_NOT_REPLACED;
    }
    int64_t outcome = io_replace(text, iron_string_cstr(&content), iron_string_byte_len(&content), durable);
    free(text);
    return outcome;
}
