/* MappedFile (io.iron, #3610): the bytes of a file read where the system
 * keeps them. Included by iron_io.c.
 *
 * A mapping is read-only and private, and it ends in one place: the drop of
 * the last reference to the MappedFile. close() only compares and marks, so
 * a task that closes the file takes nothing from another that reads it.
 *
 * What a view of it promises. The compiler and the library read an element
 * of a view once for each time it is named and take no bound from bytes, so
 * a byte that another process changes can make an answer wrong and nothing
 * else. A file that another process cuts short takes its last pages with
 * it: the read stops the program (map_fault). */

#include "runtime/iron_spin.h"

#if !defined(_WIN32)
  #include <fcntl.h>
  #include <signal.h>
  #include <sys/mman.h>
  #include <unistd.h>
#endif
#if defined(__linux__)
  #include <sys/ioctl.h>
  #ifndef FICLONE
    #define FICLONE _IOW(0x94, 9, int)
  #endif
  #ifndef MADV_POPULATE_READ
    #define MADV_POPULATE_READ 22
  #endif
#elif defined(__APPLE__)
  #include <sys/clonefile.h>
#endif

/* One mapped file. Records are linked once, never freed and used again: the
 * signal handler walks them without a lock. `start` is 0 in a record that
 * holds no mapping, and is written last. What the handler reads of the
 * record it finds (path, fd) belongs to a mapping that the faulting thread
 * holds a reference to. */
typedef struct IoMap {
    struct IoMap *next;
    _Atomic uintptr_t start;
    _Atomic size_t length;
    _Atomic bool closed;
    bool used;              /* under map_lock */
    bool snapshot;
    char *path;
    int64_t size;
    int64_t modified;       /* nanoseconds; the unit of the system on Windows */
#ifdef _WIN32
    HANDLE file;
#else
    int fd;
#endif
} IoMap;

static _Atomic(IoMap *) map_first = NULL;
static iron_spin_t map_lock;   /* zero is unlocked */
static uint8_t map_nothing[1];   /* where the view of an empty file starts */

static IoMap *map_record(void) {
    iron_spin_lock(&map_lock);
    IoMap *map = atomic_load_explicit(&map_first, memory_order_relaxed);
    while (map && map->used) map = map->next;
    if (!map) {
        map = (IoMap *)calloc(1, sizeof *map);
        if (!map) iron_oom_abort("iron_io_map.h:map_record");
        map->next = atomic_load_explicit(&map_first, memory_order_relaxed);
        atomic_store_explicit(&map_first, map, memory_order_release);
    }
    map->used = true;
    iron_spin_unlock(&map_lock);
    atomic_store_explicit(&map->closed, false, memory_order_relaxed);
    return map;
}

static void map_record_free(IoMap *map) {
    free(map->path);
    map->path = NULL;
    iron_spin_lock(&map_lock);
    map->used = false;
    iron_spin_unlock(&map_lock);
}

#ifndef _WIN32

/* ── A read past the end of a file that became shorter ─────────────────────
 * The system answers it with SIGBUS (also a read the device failed). The
 * handler is installed with the first mapping. A fault in a mapped file
 * stops the program with a message that names the file; every other SIGBUS
 * is given to the handler that was there before (a sanitizer's, a C
 * library's), or to the system. A handler that C code installs later is in
 * front of this one: when it does not pass the signal on, the program stops
 * by that handler and without this message. */
static struct sigaction map_before;

static void map_fault(int signo, siginfo_t *info, void *context) {
    int saved = errno;
    uintptr_t at = (uintptr_t)info->si_addr;
    if (info->si_code > 0) {
        for (IoMap *map = atomic_load_explicit(&map_first, memory_order_acquire); map; map = map->next) {
            uintptr_t start = atomic_load_explicit(&map->start, memory_order_acquire);
            size_t length = atomic_load_explicit(&map->length, memory_order_relaxed);
            if (start == 0 || at < start || at - start >= length) continue;
            struct stat now;
            bool shorter = fstat(map->fd, &now) == 0 && now.st_size < map->size;
            iron_panic_mapped_file_read(map->path, (int64_t)(at - start), shorter);
        }
    }
    errno = saved;
    if (map_before.sa_flags & SA_SIGINFO) {
        map_before.sa_sigaction(signo, info, context);
        return;
    }
    if (map_before.sa_handler == SIG_IGN && info->si_code <= 0) return;
    if (map_before.sa_handler != SIG_DFL && map_before.sa_handler != SIG_IGN) {
        map_before.sa_handler(signo);
        return;
    }
    /* The system's own answer: a fault happens again when this returns, a
     * signal that was sent has to be sent again. */
    struct sigaction plain;
    memset(&plain, 0, sizeof plain);
    plain.sa_handler = SIG_DFL;
    sigaction(signo, &plain, NULL);
    if (info->si_code <= 0) raise(signo);
}

static void map_watch(void) {
    static bool installed = false;   /* under map_lock */
    iron_spin_lock(&map_lock);
    if (!installed) {
        struct sigaction ours;
        memset(&ours, 0, sizeof ours);
        ours.sa_sigaction = map_fault;
        ours.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&ours.sa_mask);
        /* (map_before is complete before the handler can need it) */
        if (sigaction(SIGBUS, NULL, &map_before) == 0) installed = sigaction(SIGBUS, &ours, NULL) == 0;
    }
    iron_spin_unlock(&map_lock);
}

static int64_t map_modified(const struct stat *info) {
#ifdef __APPLE__
    return (int64_t)info->st_mtimespec.tv_sec * 1000000000 + info->st_mtimespec.tv_nsec;
#else
    return (int64_t)info->st_mtim.tv_sec * 1000000000 + info->st_mtim.tv_nsec;
#endif
}

/* ── A clone that only this program can reach ──────────────────────────────
 * Made in the directory of the file, since a clone stays in its file
 * system. Returns its descriptor, or -1 with errno: EOPNOTSUPP where the
 * file system does not clone. */
static int map_clone(int fd, const char *path) {
#if defined(__linux__) || defined(__APPLE__)
    const char *slash = strrchr(path, '/');
    size_t length = slash ? (size_t)(slash - path) + 1 : 2;
    char *place = (char *)malloc(length + sizeof ".iron-map-XXXXXX/clone");
    if (!place) { errno = ENOMEM; return -1; }
    memcpy(place, slash ? path : "./", length);
    place[length] = '\0';
#ifdef __linux__
    /* A file without a name, which O_EXCL keeps from ever getting one. */
    int clone = open(place, O_TMPFILE | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if (clone >= 0 && ioctl(clone, FICLONE, fd) != 0) {
        int saved = errno;
        close(clone);
        clone = -1;
        errno = saved == EINVAL || saved == ENOTTY || saved == EXDEV || saved == ENOSYS ? EOPNOTSUPP : saved;
    } else if (clone < 0 && (errno == EISDIR || errno == EINVAL)) {
        errno = EOPNOTSUPP;     /* (a file system without O_TMPFILE) */
    }
    free(place);
    return clone;
#else
    /* A clone gets a name first: in a directory of its own that no other
     * user can enter, and both names are gone before the bytes are read. */
    memcpy(place + length, ".iron-map-XXXXXX", sizeof ".iron-map-XXXXXX");
    int clone = -1;
    if (mkdtemp(place)) {
        size_t end = strlen(place);
        memcpy(place + end, "/clone", sizeof "/clone");
        int saved = 0;
        if (fclonefileat(fd, AT_FDCWD, place, 0) != 0) {
            saved = errno == ENOTSUP || errno == EXDEV ? EOPNOTSUPP : errno;
        } else {
            clone = open(place, O_RDONLY | O_CLOEXEC);
            if (clone < 0) saved = errno;
            unlink(place);
        }
        place[end] = '\0';
        rmdir(place);
        errno = saved;
    }
    free(place);
    return clone;
#endif
#else
    (void)fd;
    (void)path;
    errno = EOPNOTSUPP;
    return -1;
#endif
}

#endif /* !_WIN32 */

static int64_t map_refused(char *path, int error) {
    if (error == EOPNOTSUPP || error == ENODEV) iron_io_error_set(IRON_ERR_IO_UNSUPPORTED, error, 0);
    else io_error_at(path, error, true);
    free(path);
    return 0;
}

/* Maps the file; the record as a number, or 0 with the last file error. */
int64_t Iron_mappedfile__open(Iron_String name, bool snapshot) {
    io_begin();
    char *path = io_path_cstr(name);
    if (!path) {
        io_error_from_errno(errno);
        return 0;
    }
#ifdef _WIN32
    if (snapshot) return map_refused(path, EOPNOTSUPP);
    /* No other process can open the file to write, cut or delete it until
     * the handle is closed, and none that has it open for that lets this
     * open succeed. */
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        DWORD why = GetLastError();
        int error = why == ERROR_FILE_NOT_FOUND || why == ERROR_PATH_NOT_FOUND ? ENOENT
                  : why == ERROR_ACCESS_DENIED || why == ERROR_SHARING_VIOLATION ? EACCES
                  : why == ERROR_INVALID_NAME ? EINVAL : EIO;
        return map_refused(path, error);
    }
    LARGE_INTEGER size;
    FILETIME written;
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileSizeEx(file, &size) ||
        !GetFileTime(file, NULL, NULL, &written)) {
        CloseHandle(file);
        return map_refused(path, EOPNOTSUPP);
    }
    void *start = NULL;
    if (size.QuadPart > 0) {
        /* The view keeps the section, so its handle is not kept. */
        HANDLE section = CreateFileMappingA(file, NULL, PAGE_READONLY, 0, 0, NULL);
        if (section) {
            start = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
            CloseHandle(section);
        }
        if (!start) {
            CloseHandle(file);
            return map_refused(path, ENOMEM);
        }
    }
    IoMap *map = map_record();
    map->file = file;
    map->size = (int64_t)size.QuadPart;
    map->modified = (int64_t)(((uint64_t)written.dwHighDateTime << 32) | written.dwLowDateTime);
#else
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);   /* (a FIFO is refused, not waited for) */
    if (fd < 0) return map_refused(path, errno);
    struct stat info;
    int error = 0;
    if (fstat(fd, &info) != 0) error = errno;
    else if (S_ISDIR(info.st_mode)) error = EISDIR;
    else if (!S_ISREG(info.st_mode)) error = EOPNOTSUPP;
    if (error == 0 && snapshot) {
        int clone = map_clone(fd, path);
        if (clone < 0 || fstat(clone, &info) != 0) error = errno;
        close(fd);
        fd = clone;
    }
    /* A file of /proc says that it is empty and gives bytes to a read:
     * there is nothing to map, and an empty view would be a wrong answer. */
    char first;
    if (error == 0 && info.st_size == 0 && pread(fd, &first, 1, 0) > 0) error = EOPNOTSUPP;
    if (error == 0 && (uint64_t)info.st_size > (uint64_t)SIZE_MAX / 2) error = EOPNOTSUPP;
    void *start = NULL;
    if (error == 0 && info.st_size > 0) {
        map_watch();
        start = mmap(NULL, (size_t)info.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (start == MAP_FAILED) error = errno;
    }
    if (error != 0) {
        if (fd >= 0) close(fd);
        return map_refused(path, error);
    }
    IoMap *map = map_record();
    map->fd = fd;
    map->size = (int64_t)info.st_size;
    map->modified = map_modified(&info);
#endif
    map->snapshot = snapshot;
    map->path = path;
    atomic_store_explicit(&map->length, (size_t)map->size, memory_order_relaxed);
    atomic_store_explicit(&map->start, (uintptr_t)start, memory_order_release);
    return (int64_t)(uintptr_t)map;
}

int64_t Iron_mappedfile__size(int64_t file) { return ((IoMap *)(uintptr_t)file)->size; }

Iron_String Iron_mappedfile__path(int64_t file) {
    const char *path = ((IoMap *)(uintptr_t)file)->path;
    return iron_string_from_cstr(path, strlen(path));
}

Iron_View_uint8_t Iron_mappedfile__bytes(int64_t file) {
    IoMap *map = (IoMap *)(uintptr_t)file;
    if (atomic_load_explicit(&map->closed, memory_order_relaxed)) iron_panic_mapped_file_closed(map->path);
    uint8_t *start = (uint8_t *)atomic_load_explicit(&map->start, memory_order_relaxed);
    return (Iron_View_uint8_t){ start ? start : map_nothing, map->size };
}

/* 0, or the kind of the failure: the file is not the one that was mapped. A
 * clone is nobody else's, so there is nothing to compare. */
static int64_t map_compare(IoMap *map) {
    if (map->snapshot) return 0;
    int64_t size, modified;
#ifdef _WIN32
    LARGE_INTEGER now;
    FILETIME written;
    if (!GetFileSizeEx(map->file, &now) || !GetFileTime(map->file, NULL, NULL, &written)) {
        iron_io_error_set(IRON_ERR_IO_OTHER, EIO, 0);
        return IRON_ERR_IO_OTHER;
    }
    size = (int64_t)now.QuadPart;
    modified = (int64_t)(((uint64_t)written.dwHighDateTime << 32) | written.dwLowDateTime);
#else
    struct stat now;
    if (fstat(map->fd, &now) != 0) {
        iron_io_error_set(IRON_ERR_IO_OTHER, errno, 0);
        return IRON_ERR_IO_OTHER;
    }
    size = (int64_t)now.st_size;
    modified = map_modified(&now);
#endif
    if (size == map->size && modified == map->modified) return 0;
    iron_io_error_set(IRON_ERR_IO_CHANGED, 0, 0);
    return IRON_ERR_IO_CHANGED;
}

int64_t Iron_mappedfile__check(int64_t file) {
    IoMap *map = (IoMap *)(uintptr_t)file;
    io_begin();
    if (atomic_load_explicit(&map->closed, memory_order_relaxed)) {
        iron_io_error_set(IRON_ERR_IO_CLOSED, EBADF, 0);
        return IRON_ERR_IO_CLOSED;
    }
    return map_compare(map);
}

int64_t Iron_mappedfile__close(int64_t file) {
    IoMap *map = (IoMap *)(uintptr_t)file;
    io_begin();
    if (atomic_exchange_explicit(&map->closed, true, memory_order_relaxed)) return 0;
    return map_compare(map);
}

/* What the program is about to do with the bytes [from, to), of which only
 * those in the file count: 0 all of them in order, 1 read them now, 2 not
 * read them for a while. An advice: no answer of the system is a failure. */
void Iron_mappedfile__advise(int64_t file, int64_t from, int64_t to, int64_t what) {
    IoMap *map = (IoMap *)(uintptr_t)file;
    if (from < 0) from = 0;
    if (to > map->size) to = map->size;
    uintptr_t start = atomic_load_explicit(&map->start, memory_order_relaxed);
    if (start == 0 || from >= to) return;
#ifndef _WIN32
    int saved = errno;
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    uintptr_t low = start + (uintptr_t)from, high = start + (uintptr_t)to;
    if (what == 2) {
        /* Only whole pages, so that a neighbour's bytes stay. */
        low = (low + page - 1) & ~(page - 1);
        if (to < map->size) high &= ~(page - 1);
    } else {
        low &= ~(page - 1);
    }
    if (low < high) {
        void *at = (void *)low;
        size_t length = high - low;
        if (what == 0) {
            (void)madvise(at, length, MADV_SEQUENTIAL);
        } else if (what == 2) {
            /* (the bytes are the file's: a later read finds them again) */
            (void)madvise(at, length, MADV_DONTNEED);
        } else {
#ifdef __linux__
            if (madvise(at, length, MADV_POPULATE_READ) != 0)
#endif
                (void)madvise(at, length, MADV_WILLNEED);
        }
    }
    errno = saved;
#else
    (void)what;
#endif
}

/* The drop of the last reference. */
void Iron_mappedfile__release(int64_t file) {
    IoMap *map = (IoMap *)(uintptr_t)file;
    if (!map) return;
    uintptr_t start = atomic_load_explicit(&map->start, memory_order_relaxed);
    if (start) IRON_VIEW_RANGE_CHECK(start, map->size);
    atomic_store_explicit(&map->start, 0, memory_order_release);
#ifdef _WIN32
    if (start) UnmapViewOfFile((void *)start);
    CloseHandle(map->file);
#else
    if (start) munmap((void *)start, (size_t)map->size);
    close(map->fd);
#endif
    map_record_free(map);
}
