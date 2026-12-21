/* count_sync.c: a preload that counts disk syncs (#1726).
 *
 * Every fsync, fdatasync, sync_file_range and msync appends one byte to
 * $IRON_SYNC_COUNT_FILE and returns 0 without syncing. Preloaded behind
 * libeatmydata it sees nothing, since the library answers those calls
 * first: tests/ci/test_mysql_server.py starts a mysqld with both and
 * requires the file to stay empty, and one without the library to fill it. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdlib.h>
#include <sys/types.h>
#include <unistd.h>

static void count(void) {
    const char *path = getenv("IRON_SYNC_COUNT_FILE");
    if (path == NULL || path[0] == '\0') return;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    ssize_t n = write(fd, "s", 1);
    (void)n;
    close(fd);
}

int fsync(int fd) { (void)fd; count(); return 0; }
int fdatasync(int fd) { (void)fd; count(); return 0; }
int sync_file_range(int fd, off_t offset, off_t nbytes, unsigned int flags) {
    (void)fd; (void)offset; (void)nbytes; (void)flags; count(); return 0;
}
int msync(void *addr, size_t length, int flags) {
    (void)addr; (void)length; (void)flags; count(); return 0;
}
