/* io_record.h: what the compiler reads goes through here.
 *
 * `iron check`, `iron build` and `iron test` keep the result of a whole
 * command (cli/result_cache.h). A kept result may be used again only when
 * everything it was made from is as it was, so every file the compiler
 * reads, every question it asks the file system and every program it starts
 * has to be known. That is not left to a list someone keeps up to date:
 * each source of the compiler that calls one of the functions below
 * includes this header after the system's, and the calls then reach the
 * recorder. test_io_record_sources fails for a source that calls one of
 * them without the header.
 *
 * With no recorder (the default, the language server, Windows) a call is
 * the plain function.
 *
 * A call whose answer cannot change a result (reading back a file this
 * process wrote, a cache with a key of its own) is written with the name in
 * parentheses, `(fopen)(path, "rb")`, which the macros leave alone, and says
 * why in a comment. */
#ifndef IRON_UTIL_IO_RECORD_H
#define IRON_UTIL_IO_RECORD_H

#ifndef _WIN32

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    /* `path` is about to be opened with `mode`. */
    void (*file)(const char *path, const char *mode);
    /* The compiler asked whether `path` is there, and what it is. */
    void (*probe)(const char *path);
    /* The names in the directory `path` are read. */
    void (*list)(const char *path);
    /* Something happens that cannot be recorded: nothing is kept. */
    void (*poison)(const char *why);
} IronIoRecorder;

/* The recorder in force, or NULL. Set and cleared by cli/result_cache.c. */
extern const IronIoRecorder *iron_io_recorder;

static inline FILE *iron_io_fopen(const char *path, const char *mode) {
    if (iron_io_recorder) iron_io_recorder->file(path, mode);
    return (fopen)(path, mode);
}
static inline int iron_io_stat(const char *path, struct stat *st) {
    if (iron_io_recorder) iron_io_recorder->probe(path);
    return (stat)(path, st);
}
static inline int iron_io_access(const char *path, int mode) {
    if (iron_io_recorder) iron_io_recorder->probe(path);
    return (access)(path, mode);
}
static inline DIR *iron_io_opendir(const char *path) {
    if (iron_io_recorder) iron_io_recorder->list(path);
    return (opendir)(path);
}
static inline void iron_io_poison(const char *why) {
    if (iron_io_recorder) iron_io_recorder->poison(why);
}

#define fopen(path, mode) iron_io_fopen((path), (mode))
#define stat(path, st) iron_io_stat((path), (st))
#define access(path, mode) iron_io_access((path), (mode))
#define opendir(path) iron_io_opendir(path)
#define open(...) (iron_io_poison("open"), (open)(__VA_ARGS__))
#define popen(cmd, mode) (iron_io_poison("popen"), (popen)((cmd), (mode)))
#define posix_spawn(...) (iron_io_poison("posix_spawn"), (posix_spawn)(__VA_ARGS__))
#define posix_spawnp(...) (iron_io_poison("posix_spawnp"), (posix_spawnp)(__VA_ARGS__))
#define dlopen(path, flags) (iron_io_poison("dlopen"), (dlopen)((path), (flags)))

#else

static inline void iron_io_poison(const char *why) { (void)why; }

#endif /* !_WIN32 */

#endif /* IRON_UTIL_IO_RECORD_H */
