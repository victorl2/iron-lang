/* fault.c: a library to preload (LD_PRELOAD) under a program that calls
 * IO.replace_file (#3269). It stands between the program and the C library
 * for the calls a replacement makes, writes down their order, and makes one
 * of them fail, or ends the process there. The runtime has no hook for it:
 * what runs is what a program runs.
 *
 *   REPLACE_TRACE=FILE          one line per call: open, write N, chmod,
 *                               sync file, close, rename, sync directory,
 *                               unlink
 *   REPLACE_FAULT=OP:WHEN:WHAT  OP is open, write, chmod, sync, close,
 *                               rename or syncdir. WHEN is `before` (the
 *                               call is not made) or `after` (it is made,
 *                               and then reported as failed). WHAT is an
 *                               error number, or `kill`. Once: the first
 *                               such call.
 *   REPLACE_FAULT=write:short:N each write takes at most N bytes
 *   REPLACE_FAULT=write:full:N  the device has room for N bytes in all
 *
 * Only the temporary file (.iron-replace-*) and the directory it is in are
 * touched. Linux, glibc. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int temporary = -1, folder = -1, used = 0;
static size_t taken = 0;

static void trace(const char *line) {
    const char *path = getenv("REPLACE_TRACE");
    if (!path) return;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return;
    (void)!syscall(SYS_write, fd, line, strlen(line));
    (void)syscall(SYS_close, fd);
}

/* The WHAT of the fault when it is `op` at `when`, else NULL. */
static const char *fault(const char *op, const char *when) {
    const char *spec = getenv("REPLACE_FAULT");
    size_t a = strlen(op), b = strlen(when);
    if (!spec || strncmp(spec, op, a) != 0 || spec[a] != ':') return NULL;
    spec += a + 1;
    if (strncmp(spec, when, b) != 0 || spec[b] != ':') return NULL;
    return spec + b + 1;
}

/* Whether the call fails here, with errno set. */
static int fails(const char *op, const char *when) {
    const char *what = used ? NULL : fault(op, when);
    if (!what) return 0;
    used = 1;
    if (strcmp(what, "kill") == 0) {
        kill(getpid(), SIGKILL);
        for (;;) pause();
    }
    errno = atoi(what);
    return 1;
}

#define REAL(name) ((__typeof__(&name))dlsym(RTLD_NEXT, #name))

int openat(int dir, const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list more;
        va_start(more, flags);
        mode = va_arg(more, mode_t);
        va_end(more);
    }
    if (strncmp(path, ".iron-replace-", 14) != 0) return REAL(openat)(dir, path, flags, mode);
    trace(flags & O_EXCL ? "open\n" : "open without O_EXCL\n");
    if (fails("open", "before")) return -1;
    temporary = REAL(openat)(dir, path, flags, mode);
    folder = dir;
    (void)fails("open", "after");   /* (kill) */
    return temporary;
}

ssize_t write(int fd, const void *data, size_t length) {
    if (fd != temporary) return REAL(write)(fd, data, length);
    if (fails("write", "before")) return -1;
    const char *at_most = fault("write", "short");
    if (at_most && length > (size_t)atol(at_most)) length = (size_t)atol(at_most);
    const char *room = fault("write", "full");
    if (room) {
        size_t left = (size_t)atol(room) - taken;
        if (left == 0) { errno = ENOSPC; return -1; }
        if (length > left) length = left;
    }
    ssize_t put = REAL(write)(fd, data, length);
    if (put > 0) taken += (size_t)put;
    char line[64];
    snprintf(line, sizeof line, "write %zd\n", put);
    trace(line);
    if (fails("write", "after")) return -1;
    return put;
}

int fchmod(int fd, mode_t mode) {
    if (fd != temporary) return REAL(fchmod)(fd, mode);
    trace("chmod\n");
    if (fails("chmod", "before")) return -1;
    return REAL(fchmod)(fd, mode);
}

int fsync(int fd) {
    const char *op = fd == temporary ? "sync" : fd == folder ? "syncdir" : NULL;
    if (!op) return REAL(fsync)(fd);
    if (fails(op, "before")) return -1;
    int result = REAL(fsync)(fd);
    trace(fd == temporary ? "sync file\n" : "sync directory\n");
    if (fails(op, "after")) return -1;
    return result;
}

int close(int fd) {
    if (fd != temporary || fd < 0) return REAL(close)(fd);
    temporary = -1;
    int result = REAL(close)(fd);
    trace("close\n");
    if (fails("close", "after")) return -1;
    return result;
}

int renameat(int from, const char *old, int to, const char *new) {
    if (strncmp(old, ".iron-replace-", 14) != 0) return REAL(renameat)(from, old, to, new);
    if (fails("rename", "before")) return -1;
    int result = REAL(renameat)(from, old, to, new);
    trace("rename\n");
    if (fails("rename", "after")) return -1;
    return result;
}

int unlinkat(int dir, const char *path, int flags) {
    if (strncmp(path, ".iron-replace-", 14) == 0) trace("unlink\n");
    return REAL(unlinkat)(dir, path, flags);
}
