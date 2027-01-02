/* iron_os.c: the platform behind the freestanding runtime header.
 *
 * iron_runtime.h declares memory, output, thread and lock primitives as
 * plain functions so that generated C and the header's inline helpers
 * never include a libc or OS header (#235). This file is the one place
 * that does: it forwards the memory calls to libc and implements the
 * threading handles over pthreads or Win32 inside the opaque storage the
 * header declares, with static assertions that the storage fits. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
  #define _GNU_SOURCE 1   /* sched_getaffinity / CPU_COUNT for OS.cpu_count */
#endif
#include "runtime/iron_runtime.h"
#include "runtime/iron_errors.h"
#include "runtime/iron_spin.h"
#include "runtime/iron_sched.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>

#ifdef _WIN32
  #include <io.h>
  #include <fcntl.h>
  #include <sys/stat.h>
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#else
  #include <fcntl.h>
  #include <pthread.h>
  #include <sched.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif
#ifdef __APPLE__
  #include <sys/types.h>
  #include <sys/sysctl.h>
#endif
#ifdef __linux__
  #include <sched.h>
  #include <sys/mman.h>
#endif
#ifdef __GLIBC__
  #include <malloc.h>
#endif
#include <stdarg.h>
#if defined(__linux__) && defined(__aarch64__)
#include <sys/auxv.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>

/* Cross bundles link without a compiler runtime initializer. Probe the
 * x86-64 psABI levels directly, including the OS vector register state. */
__attribute__((target("xsave")))
static unsigned long long iron_xcr0(void) {
    return __builtin_ia32_xgetbv(0);
}

static unsigned iron_x86_levels(void) {
    unsigned a, b, c, d, extended, leaf1;
    const unsigned v2 = bit_CMPXCHG16B | bit_POPCNT | bit_SSE3 | bit_SSSE3 | bit_SSE4_1 | bit_SSE4_2;
    const unsigned v3 = bit_AVX | bit_F16C | bit_FMA | bit_MOVBE | bit_OSXSAVE;
    const unsigned v3_leaf7 = bit_AVX2 | bit_BMI | bit_BMI2;
    const unsigned v4 = bit_AVX512F | bit_AVX512BW | bit_AVX512CD | bit_AVX512DQ | bit_AVX512VL;

    if (!__get_cpuid(1, &a, &b, &leaf1, &d) || (leaf1 & v2) != v2 ||
        !__get_cpuid(0x80000001u, &a, &b, &extended, &d) || !(extended & bit_LAHF_LM)) return 0;
    if ((leaf1 & v3) != v3 || !(extended & bit_LZCNT) ||
        !__get_cpuid_count(7, 0, &a, &b, &c, &d) || (b & v3_leaf7) != v3_leaf7) return 1u;
    unsigned long long xcr0 = iron_xcr0();
    if ((xcr0 & 0x6u) != 0x6u) return 1u; /* SSE and YMM state */
    unsigned levels = 3u;
    if (leaf1 & bit_PCLMUL) levels |= 16u;
    if ((b & v4) == v4 && (xcr0 & 0xe6u) == 0xe6u) levels |= 4u; /* opmask and ZMM state */
    return levels;
}
#endif

unsigned iron_simd_cpu_features(void) {
    const char *cap = getenv("IRON_CPU");
    unsigned features = 0;
#if defined(__x86_64__) || defined(_M_X64)
    if (cap && (!strcmp(cap, "x86-64") || !strcmp(cap, "baseline"))) return 0;
    features = iron_x86_levels();
    if (cap && !strcmp(cap, "x86-64-v2")) return features & 1u;
    if (cap && !strcmp(cap, "x86-64-v3")) return features & 3u;
    if (cap && !strcmp(cap, "x86-64-v3+pclmul")) return features & (3u | 16u);
    if (cap && !strcmp(cap, "x86-64-v4")) return features & 7u;
#elif defined(__aarch64__) || defined(_M_ARM64)
    if (cap && (!strcmp(cap, "armv8-a") || !strcmp(cap, "baseline"))) return 0;
#if defined(__linux__)
    unsigned long hw = getauxval(AT_HWCAP);
    if ((hw & (HWCAP_AES | HWCAP_PMULL)) == (HWCAP_AES | HWCAP_PMULL)) features |= 8u;
#elif defined(__APPLE__)
    int pmull = 0;
    size_t size = sizeof(pmull);
    if (!sysctlbyname("hw.optional.arm.FEAT_PMULL", &pmull, &size, NULL, 0) && pmull) features |= 8u;
#elif defined(_WIN32)
    if (IsProcessorFeaturePresent(PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE)) features |= 8u;
#endif
#endif
    return cap && !strcmp(cap, "baseline") ? 0 : features;
}

/* ── Memory ─────────────────────────────────────────────────────────────── */

/* A request for zero bytes gets one: malloc(0) may return NULL and
 * realloc(p, 0) may free p and return NULL, which every caller reads as
 * out of memory (a list of an object with no fields aborted on push). */
void  *(iron_mem_alloc)(size_t size)                      { return malloc(size ? size : 1); }
void  *(iron_mem_calloc)(size_t count, size_t size)       { return calloc(count ? count : 1, size ? size : 1); }
/* A list buffer an element pointer is borrowed from (iron_list_pin) must
 * not move or go away while the borrowing call runs (#543). */
void  *(iron_mem_realloc)(void *ptr, size_t size) {
    IRON_LIST_PIN_CHECK(ptr);
    IRON_VIEW_FREE_CHECK(ptr);
    IRON_LENT_BLOCK_GONE(ptr);
    return realloc(ptr, size ? size : 1);
}
/* (Out of line, and ends in the free, so that a free with nothing pinned
 * is two loads and a jump: it saves no register for the checks.) */
static __attribute__((noinline, cold)) void mem_free_checked(void *ptr) {
    IRON_LIST_PIN_CHECK(ptr);
    IRON_VIEW_FREE_CHECK(ptr);
    IRON_LENT_BLOCK_GONE(ptr);
    free(ptr);
}
void   iron_mem_free(void *ptr) {
    if (__builtin_expect((atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) |
                          atomic_load_explicit(&iron_view_pin_count, memory_order_relaxed)) != 0, 0)) {
        mem_free_checked(ptr);
        return;
    }
    free(ptr);
}

#include "runtime/iron_cells_impl.h"

const Iron_UnitCell iron_unit_cells[IRON_UNIT_CELL_TAGS] = {
    { .tag = 0 }, { .tag = 1 }, { .tag = 2 }, { .tag = 3 }, { .tag = 4 }, { .tag = 5 }, { .tag = 6 }, { .tag = 7 },
    { .tag = 8 }, { .tag = 9 }, { .tag = 10 }, { .tag = 11 }, { .tag = 12 }, { .tag = 13 }, { .tag = 14 }, { .tag = 15 },
    { .tag = 16 }, { .tag = 17 }, { .tag = 18 }, { .tag = 19 }, { .tag = 20 }, { .tag = 21 }, { .tag = 22 }, { .tag = 23 },
    { .tag = 24 }, { .tag = 25 }, { .tag = 26 }, { .tag = 27 }, { .tag = 28 }, { .tag = 29 }, { .tag = 30 }, { .tag = 31 },
};

/* The buffer of a fill(n, v) call site (iron_runtime.h): the number of
 * elements it has room for is kept in a 16-byte header before them, which
 * also keeps the elements aligned as malloc would. */
#define IRON_FILL_HEAP_HEADER 16
void *iron_fill_heap(void *buf, int64_t n, size_t elem_size) {
    int64_t cap = 0;
    if (buf) memcpy(&cap, (char *)buf - IRON_FILL_HEAP_HEADER, sizeof cap);
    if (n <= cap) return buf;
    if (buf) iron_mem_free((char *)buf - IRON_FILL_HEAP_HEADER);
    if (elem_size && (uint64_t)n > ((uint64_t)PTRDIFF_MAX - IRON_FILL_HEAP_HEADER) / elem_size)
        iron_oom_abort("fill");
    char *block = (char *)iron_mem_alloc(IRON_FILL_HEAP_HEADER + (size_t)n * elem_size);
    if (!block) iron_oom_abort("fill");
    memcpy(block, &n, sizeof n);
    return block + IRON_FILL_HEAP_HEADER;
}
void iron_fill_heap_release(void *buf) {
    if (buf) iron_mem_free((char *)buf - IRON_FILL_HEAP_HEADER);
}

void  *iron_mem_copy(void *dst, const void *src, size_t n) { return memcpy(dst, src, n); }
void  *iron_mem_move(void *dst, const void *src, size_t n) { return memmove(dst, src, n); }
void  *iron_mem_set(void *dst, int byte, size_t n)        { return memset(dst, byte, n); }
int    iron_mem_cmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
size_t iron_cstr_len(const char *s)                       { return strlen(s); }
int    iron_cstr_cmp(const char *a, const char *b)        { return strcmp(a, b); }
void   iron_sort(void *base, size_t count, size_t size,
                 int (*cmp)(const void *, const void *))  { qsort(base, count, size, cmp); }

/* sort_by() in two steps, between which the caller asks for the views of
 * what is about to move (#4113). The first is a stable merge of indices: the
 * callback has finished before anything moves. It gives NULL when every
 * element stays, else 2 * count indices for iron_mem_free: the value at
 * from[i] goes to i, and room for the second. */
size_t *iron_sort_by_order(int64_t count, const void *tracked,
                           const void *keys, int64_t key_count, size_t width,
                           int (*compare)(const void *, const void *)) {
    if (count != key_count) {
        fflush(stdout);  /* the program's earlier output comes first */
        fprintf(stderr, "iron: panic: the list changed while sort_by computed its keys\n");
        fflush(stderr);
        abort();
    }
    if (count < 2) return NULL;
    const unsigned char *key = keys;
    size_t n = (size_t)count;
    size_t first = 1;
    while (first < n && compare(key + (first - 1) * width, key + first * width) <= 0)
        first++;
    if (first == n) return NULL;

    if (n > SIZE_MAX / (2 * sizeof(size_t))) iron_oom_abort("sort_by");
    size_t *buf = iron_mem_alloc(2 * n * sizeof(size_t));
    if (!buf) iron_oom_abort("sort_by");
    size_t *order = buf, *out = buf + n;
    for (size_t i = 0; i < n; i++) order[i] = i;
    for (size_t run = 1; run < n; run *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * run) {
            size_t mid = lo + run < n ? lo + run : n;
            size_t hi = mid + run < n ? mid + run : n;
            size_t a = lo, b = mid;
            for (size_t i = lo; i < hi; i++) {
                bool take_a = b == hi || (a < mid &&
                    compare(key + order[a] * width, key + order[b] * width) <= 0);
                out[i] = take_a ? order[a++] : order[b++];
            }
        }
        size_t *swap = order;
        order = out;
        out = swap;
    }

    if (order != buf) memcpy(buf, order, n * sizeof(size_t));
    if (tracked && atomic_load_explicit(&iron_list_pin_count, memory_order_relaxed) &&
        iron_list_row_leaves(tracked, n, buf))
        iron_list_pinned_panic(tracked);
    return buf;
}

/* Puts the values of one array in that order, a cycle at a time with one
 * scratch value, and takes along what holds them: the rows of a list, or
 * each column of one kept in columns. Moving the bytes transfers ownership:
 * no element is copied or dropped. */
void iron_sort_by_move(size_t *from, void *rows, int64_t count, size_t stride) {
    size_t n = (size_t)count, *left = from + n;
    if (!stride) return;
    iron_list_permuting(rows, n, stride, from);
    unsigned char few[256], *base = rows;
    unsigned char *tmp = stride <= sizeof few ? few : iron_mem_alloc(stride);
    if (!tmp) iron_oom_abort("sort_by");
    memcpy(left, from, n * sizeof(size_t));
    for (size_t i = 0; i < n; i++) {
        if (left[i] == i) continue;
        memcpy(tmp, base + i * stride, stride);
        size_t at = i;
        while (left[at] != i) {
            size_t next = left[at];
            memcpy(base + at * stride, base + next * stride, stride);
            left[at] = at;
            at = next;
        }
        memcpy(base + at * stride, tmp, stride);
        left[at] = at;
    }
    if (tmp != few) iron_mem_free(tmp);
}

void iron_allocator_init(void) {
#ifdef __GLIBC__
    static bool configured = false;
    if (configured) return;
    configured = true;
    const char *arena_env = getenv("MALLOC_ARENA_MAX");
    const char *tunables = getenv("GLIBC_TUNABLES");
    if ((arena_env && *arena_env) ||
        (tunables && strstr(tunables, "glibc.malloc.arena_max=") != NULL)) return;
    int cpus = (int)Iron_os_cpu_count();
    int arenas = cpus < 2 ? 2 : cpus > 4 ? 4 : cpus;
    (void)mallopt(M_ARENA_MAX, arenas);
#endif
}

/* ── Standard streams and process exit ──────────────────────────────────── */

void iron_out_write(const char *bytes, size_t n) { fwrite(bytes, 1, n, stdout); }
void iron_err_write(const char *bytes, size_t n) { fwrite(bytes, 1, n, stderr); }
void iron_out_flush(void)                        { fflush(stdout); }
void iron_abort(void)                            { fflush(stdout); fflush(stderr); abort(); }
void iron_panic_null_box(void) {
    fflush(stdout);
    fputs("iron: panic: unwrap() on null Box\n", stderr);
    fflush(stderr);
    abort();
}

/* ── Debug traps (#388) ──────────────────────────────────────────────────
 * The checks of a --debug build call iron_debug_panic_stop just before a
 * panic; when it returns true they run a breakpoint instruction in the Iron
 * function (IRON_DEBUG_BREAK in iron_runtime.h). Asked at the panic, not
 * once at startup, so a debugger attached to a running program counts. */
char iron_debug_panic_message[512];

static bool iron_debugger_attached(void) {
#if defined(_WIN32)
    return IsDebuggerPresent() != 0;
#elif defined(__APPLE__)
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)getpid() };
    struct kinfo_proc info;
    size_t size = sizeof info;
    memset(&info, 0, sizeof info);
    if (sysctl(mib, 4, &info, &size, NULL, 0) != 0) return false;
    return (info.kp_proc.p_flag & P_TRACED) != 0;
#elif defined(__linux__)
    /* TracerPid in /proc/self/status: nonzero while ptrace-attached. */
    char buf[2048];
    int fd = open("/proc/self/status", O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    const char *t = strstr(buf, "TracerPid:");
    if (!t) return false;
    t += 10;
    while (*t == ' ' || *t == '\t') t++;
    return *t >= '1' && *t <= '9';
#else
    return false;
#endif
}

bool iron_debug_panic_stop(const char *site_file, int site_line, const char *fmt, ...) {
    if (site_file && site_line <= 0) return false;  /* a runtime body: no Iron line */
    if (!iron_debugger_attached()) return false;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(iron_debug_panic_message, sizeof iron_debug_panic_message, fmt, ap);
    va_end(ap);
    fflush(stdout);
    if (site_file)
        fprintf(stderr, "panic: %s at %s:%d\n", iron_debug_panic_message, site_file, site_line);
    else
        fprintf(stderr, "panic: %s\n", iron_debug_panic_message);
    fflush(stderr);
    return true;
}

/* ── The last file error of this thread (#1868) ─────────────────────────────
 * A file operation of the runtime or of the io module that fails leaves
 * here what is known: the kind of failure (an IRON_ERR_IO_* code), the
 * system's error number (0 when the failure is not the system's) and a
 * count (the limit a file exceeded, or the bytes that reached a file
 * before a write failed). The Iron side of the operation reads it at once
 * and builds the IOError its Result carries (stdlib/filehandle.iron). */
#ifdef IRON_TASKS_VIRTUAL
typedef struct { int64_t code; int64_t sys; int64_t count; } IronIoLast;
static IronTaskSlot iron_io_last_slot;
#define iron_io_last (*(IronIoLast *)iron_task_slot(&iron_io_last_slot, sizeof(IronIoLast)))
#else
static _Thread_local struct { int64_t code; int64_t sys; int64_t count; } iron_io_last;
#endif

int64_t iron_io_error_kind(int sys_errno) {
    switch (sys_errno) {
        case ENOENT: return IRON_ERR_IO_NOT_FOUND;
        case EACCES:
        case EPERM:
#ifdef EROFS
        case EROFS:
#endif
            return IRON_ERR_IO_PERMISSION;
        case EEXIST: return IRON_ERR_IO_ALREADY_EXISTS;
        case ENOTDIR: return IRON_ERR_IO_NOT_DIRECTORY;
        case EISDIR: return IRON_ERR_IO_IS_DIRECTORY;
        case EINVAL:
        case ENAMETOOLONG: return IRON_ERR_IO_INVALID_ARGUMENT;
        case ENOSPC:
#ifdef EDQUOT
        case EDQUOT:
#endif
            return IRON_ERR_IO_DISK_FULL;
        default: return IRON_ERR_IO_OTHER;
    }
}

/* The kind of a failure the system reported for `path`. On POSIX this is
 * the kind of the error number. Windows names two failures differently,
 * and the kinds are part of what a program matches on, so they are made
 * the same here (#1904):
 *
 *   - opening a directory as a file is refused with EACCES, where POSIX
 *     says EISDIR: when `opened_as_file` and the path is a directory, the
 *     kind is IS_DIRECTORY, not PERMISSION;
 *   - a path that goes through a file ("file.txt/x", or listing a file)
 *     is ENOENT, where POSIX says ENOTDIR: when the path or the nearest
 *     ancestor that exists is not a directory, the kind is NOT_DIRECTORY,
 *     not NOT_FOUND.
 *
 * `*sys_errno` becomes the number that goes with the kind (EISDIR,
 * ENOTDIR), so that the kind and the number of a failure agree on every
 * platform. */
int64_t iron_io_error_kind_at(const char *path, int *sys_errno, bool opened_as_file) {
    int64_t code = iron_io_error_kind(*sys_errno);
#ifdef _WIN32
    if (!path) return code;
    if (code == IRON_ERR_IO_PERMISSION && opened_as_file) {
        struct _stat64 st;
        if (_stat64(path, &st) == 0 && (st.st_mode & _S_IFDIR)) {
            code = IRON_ERR_IO_IS_DIRECTORY;
            *sys_errno = EISDIR;
        }
    } else if (code == IRON_ERR_IO_NOT_FOUND) {
        size_t len = strlen(path);
        char *prefix = (char *)malloc(len + 1);
        if (!prefix) return code;
        memcpy(prefix, path, len + 1);
        /* The path itself first, then each ancestor, up to the first that
         * exists: what it is decides. */
        while (len > 0) {
            struct _stat64 st;
            if (_stat64(prefix, &st) == 0) {
                if (!(st.st_mode & _S_IFDIR)) {
                    code = IRON_ERR_IO_NOT_DIRECTORY;
                    *sys_errno = ENOTDIR;
                }
                break;
            }
            while (len > 0 && prefix[len - 1] != '/' && prefix[len - 1] != '\\') len--;
            while (len > 0 && (prefix[len - 1] == '/' || prefix[len - 1] == '\\')) len--;
            prefix[len] = '\0';
        }
        free(prefix);
    }
#else
    (void)path;
    (void)opened_as_file;
#endif
    return code;
}

void iron_io_error_set(int64_t code, int sys_errno, int64_t count) {
    iron_io_last.code = code;
    iron_io_last.sys = sys_errno;
    iron_io_last.count = count;
}

int64_t iron_io_error_code(void) { return iron_io_last.code; }

int64_t Iron_filehandle__error_code(void)  { return iron_io_last.code; }
int64_t Iron_filehandle__error_errno(void) { return iron_io_last.sys; }
int64_t Iron_filehandle__error_count(void) { return iron_io_last.count; }

/* The system's message for the error number, or what the runtime knows
 * when the failure was not the system's. */
Iron_String Iron_filehandle__error_message(void) {
    const char *text;
    if (iron_io_last.sys != 0) {
        text = strerror((int)iron_io_last.sys);
    } else {
        switch (iron_io_last.code) {
            case IRON_ERR_IO_READ:      text = "the read stopped before the end of the file"; break;
            case IRON_ERR_IO_WRITE:     text = "the write did not complete"; break;
            case IRON_ERR_IO_NO_MEMORY: text = "out of memory"; break;
            default:                    text = "the operation failed"; break;
        }
    }
    if (!text) text = "the operation failed";
    return iron_string_from_cstr(text, strlen(text));
}

/* ── FileHandle ─────────────────────────────────────────────────────────────
 * FileHandle.open(path, mode). The four modes (the order of OpenMode in
 * stdlib/filehandle.iron):
 *
 *   IRON_FH_READ        read only; the file must exist
 *   IRON_FH_WRITE       write only; creates the file or empties it
 *   IRON_FH_APPEND      write only; creates the file; every write goes to
 *                       its end
 *   IRON_FH_READ_WRITE  read and write; creates the file; an existing file
 *                       keeps its contents
 *
 * A path that is empty or holds a zero byte opens nothing (-1), and a
 * directory is refused in every mode (POSIX opens one for reading and
 * fails at the first read). On failure the reason is this thread's last
 * file error. */
#define IRON_FH_READ        0
#define IRON_FH_WRITE       1
#define IRON_FH_APPEND      2
#define IRON_FH_READ_WRITE  3

static void fh_register(int fd, int mode, const char *path, size_t len);

/* The functions of file handles that go to the disk (iron_task_locals.h). */
#ifndef IRON_TASKS_VIRTUAL
#define IRON_MAY_BLOCK
#endif

int iron_filehandle_open(const char *path, size_t len, int mode) {
    IRON_MAY_BLOCK
    if (!path || len == 0 || memchr(path, '\0', len) != NULL ||
        mode < IRON_FH_READ || mode > IRON_FH_READ_WRITE) {
        iron_io_error_set(IRON_ERR_IO_INVALID_ARGUMENT, 0, 0);
        return -1;
    }
#ifdef _WIN32
    int flags = _O_BINARY | _O_NOINHERIT;
    switch (mode) {
        case IRON_FH_READ:   flags |= _O_RDONLY; break;
        case IRON_FH_WRITE:  flags |= _O_WRONLY | _O_CREAT | _O_TRUNC; break;
        case IRON_FH_APPEND: flags |= _O_WRONLY | _O_CREAT | _O_APPEND; break;
        default:             flags |= _O_RDWR | _O_CREAT; break;
    }
    int fd = _open(path, flags, _S_IREAD | _S_IWRITE);
#else
    int flags = O_CLOEXEC;
    switch (mode) {
        case IRON_FH_READ:   flags |= O_RDONLY; break;
        case IRON_FH_WRITE:  flags |= O_WRONLY | O_CREAT | O_TRUNC; break;
        case IRON_FH_APPEND: flags |= O_WRONLY | O_CREAT | O_APPEND; break;
        default:             flags |= O_RDWR | O_CREAT; break;
    }
    int fd = open(path, flags, 0666);
#endif
    if (fd < 0) {
        int saved = errno;
        int64_t code = iron_io_error_kind_at(path, &saved, true);
        iron_io_error_set(code, saved, 0);
        return -1;
    }
#ifndef _WIN32
    if (mode == IRON_FH_READ) {
        struct stat opened;
        if (fstat(fd, &opened) == 0 && S_ISDIR(opened.st_mode)) {
            close(fd);
            iron_io_error_set(IRON_ERR_IO_IS_DIRECTORY, EISDIR, 0);
            return -1;
        }
    }
#endif
    fh_register(fd, mode, path, len);
    return fd;
}

/* Which FileHandle owns an open descriptor. A FileHandle value is a small
 * record that generated code copies freely (a match subject, a loop
 * variable, a payload binding), so `close()` may run on a copy while the
 * owner still holds the descriptor number, and the owner's drop then
 * closes that number again. By then the number may belong to another file
 * or socket of the program. So every open gets a stamp, the handle
 * carries it, and a close or an operation does something only while the
 * descriptor is still registered under that stamp: the first close of a
 * handle closes the file, every later one (through any copy) does
 * nothing, and a read or a write through a closed handle fails without
 * reaching whatever has the number now.
 *
 * A handle is reached through a `shared` reference (FileHandle.open
 * gives one), and the thread rule lets such a reference cross tasks. So a
 * close can come from one task while an operation of another is inside
 * the system: the entry counts the operations that run (`busy`), a close
 * that finds one unregisters the stamp at once (no new operation starts)
 * and leaves the descriptor open (`closing`), and the last operation to
 * finish closes it. The number therefore cannot be given to another file
 * while a call still uses it.
 *
 * The entry also keeps the path the file was opened with, for the IOError
 * of an operation that fails (#2209), and the mode. Both stay after the
 * close, under `last`, so that the error of a use after close names the
 * file too. When a FileHandle is opened under the same descriptor number
 * while the closed handle may still be held, its stamp and path move to
 * a list of closed files (g_fh_closed), and the drop of the handle
 * (iron_filehandle_drop) forgets them: a path is kept exactly as long as
 * a handle can ask for it. */
typedef struct {
    int64_t stamp;   /* the open registered here; 0: none */
    int64_t last;    /* the open `path` and `mode` belong to */
    char   *path;    /* zero-terminated copy; NULL when not known */
    size_t  path_len;
    int     mode;
    int     busy;    /* operations running on the descriptor now */
    bool    closing; /* closed while busy: the last of them closes it */
    bool    regular; /* a regular file (it has a position to guard) */
} FhEntry;

/* A file that was closed by close(), whose descriptor number has another
 * file now, and whose handle has not been dropped yet. */
typedef struct {
    int64_t stamp;
    char   *path;
    size_t  path_len;
} FhClosed;

static FhClosed   *g_fh_closed;
static size_t      g_fh_closed_len;
static size_t      g_fh_closed_cap;

static iron_spin_t g_fh_lock = IRON_SPIN_INIT;
static FhEntry    *g_fh;             /* by descriptor */
static size_t      g_fh_cap;
static int64_t     g_fh_next;

static void fh_lock(void) {
    iron_spin_lock(&g_fh_lock);
}
static void fh_unlock(void) {
    iron_spin_unlock(&g_fh_lock);
}

static void fh_register(int fd, int mode, const char *path, size_t len) {
    if (fd < 0) return;
    bool regular = false;
#ifdef _WIN32
    struct _stat64 opened;
    if (_fstat64(fd, &opened) == 0 && (opened.st_mode & _S_IFREG)) regular = true;
#else
    struct stat opened;
    if (fstat(fd, &opened) == 0 && S_ISREG(opened.st_mode)) regular = true;
#endif
    char *copy = NULL;
    if (path) {
        copy = (char *)malloc(len + 1);
        if (!copy) iron_oom_abort("iron_os.c:fh_register");
        memcpy(copy, path, len);
        copy[len] = '\0';
    }
    fh_lock();
    if ((size_t)fd >= g_fh_cap) {
        size_t cap = g_fh_cap ? g_fh_cap : 64;
        while (cap <= (size_t)fd) cap *= 2;
        FhEntry *grown = (FhEntry *)realloc(g_fh, cap * sizeof(FhEntry));
        if (!grown) {
            fh_unlock();
            iron_oom_abort("iron_os.c:fh_register");
        }
        memset(grown + g_fh_cap, 0, (cap - g_fh_cap) * sizeof(FhEntry));
        g_fh = grown;
        g_fh_cap = cap;
    }
    FhEntry *entry = &g_fh[fd];
    char *old = entry->path;
    if (old && entry->last != 0) {
        /* The file that had this number was closed by close() and its
         * handle is not dropped yet: keep its path for it. */
        if (g_fh_closed_len == g_fh_closed_cap) {
            size_t cap = g_fh_closed_cap ? g_fh_closed_cap * 2 : 8;
            FhClosed *grown = (FhClosed *)realloc(g_fh_closed, cap * sizeof(FhClosed));
            if (!grown) {
                fh_unlock();
                iron_oom_abort("iron_os.c:fh_register");
            }
            g_fh_closed = grown;
            g_fh_closed_cap = cap;
        }
        g_fh_closed[g_fh_closed_len].stamp = entry->last;
        g_fh_closed[g_fh_closed_len].path = old;
        g_fh_closed[g_fh_closed_len].path_len = entry->path_len;
        g_fh_closed_len++;
        old = NULL;
    }
    entry->stamp = ++g_fh_next;
    entry->last = entry->stamp;
    entry->path = copy;
    entry->path_len = copy ? len : 0;
    entry->mode = mode;
    entry->busy = 0;
    entry->closing = false;
    entry->regular = regular;
    fh_unlock();
    free(old);
}

void iron_filehandle_register(int fd) {
    fh_register(fd, IRON_FH_READ_WRITE, NULL, 0);
}

int64_t iron_filehandle_stamp(int fd) {
    int64_t stamp = 0;
    if (fd < 0) return 0;
    fh_lock();
    if ((size_t)fd < g_fh_cap) stamp = g_fh[fd].stamp;
    fh_unlock();
    return stamp;
}

int64_t Iron_filehandle__open_fd(Iron_String path, int64_t mode) {
    if (mode < IRON_FH_READ || mode > IRON_FH_READ_WRITE) mode = -1;
    return iron_filehandle_open(iron_string_cstr(&path), iron_string_byte_len(&path),
                                (int)mode);
}

/* Closes the descriptor when it is still registered under `stamp`. With
 * `forget`, the handle is going away too: nothing will ask for the path
 * of this stamp again. */
static void fh_close(int fd, int64_t stamp, bool forget) {
    IRON_MAY_BLOCK
    if (fd < 0 || stamp == 0) return;
    bool owned = false;
    char *path = NULL;
    fh_lock();
    if ((size_t)fd < g_fh_cap && g_fh[fd].stamp == stamp) {
        g_fh[fd].stamp = 0;
        if (g_fh[fd].busy > 0) g_fh[fd].closing = true;   /* fh_end closes it */
        else owned = true;
    }
    if (forget) {
        if ((size_t)fd < g_fh_cap && g_fh[fd].last == stamp) {
            path = g_fh[fd].path;
            g_fh[fd].path = NULL;
            g_fh[fd].path_len = 0;
            g_fh[fd].last = 0;
        } else {
            for (size_t i = 0; i < g_fh_closed_len; i++) {
                if (g_fh_closed[i].stamp != stamp) continue;
                path = g_fh_closed[i].path;
                g_fh_closed[i] = g_fh_closed[--g_fh_closed_len];
                break;
            }
        }
    }
    fh_unlock();
    free(path);
    if (!owned) return;
#ifdef _WIN32
    _close(fd);
#else
    close(fd);
#endif
}

/* h.close(): the handle stays and may be asked again. */
void iron_filehandle_close(int fd, int64_t stamp) {
    fh_close(fd, stamp, false);
}

/* The drop of a FileHandle: closes the file when it is still open. */
void iron_filehandle_drop(int fd, int64_t stamp) {
    fh_close(fd, stamp, true);
}

/* The path the handle was opened with: of the open file, or of a file
 * that was closed (under its descriptor number while no other FileHandle
 * was opened there since, in the list of closed files after that). ""
 * when it is not known: a descriptor that was registered without a path. */
Iron_String Iron_filehandle__path(int64_t fd, int64_t stamp) {
    Iron_String out = iron_string_from_cstr("", 0);
    if (stamp == 0) return out;
    fh_lock();
    if (fd >= 0 && (uint64_t)fd < (uint64_t)g_fh_cap && g_fh[fd].last == stamp) {
        if (g_fh[fd].path) out = iron_string_from_cstr(g_fh[fd].path, g_fh[fd].path_len);
    } else {
        for (size_t i = 0; i < g_fh_closed_len; i++) {
            if (g_fh_closed[i].stamp != stamp) continue;
            out = iron_string_from_cstr(g_fh_closed[i].path, g_fh_closed[i].path_len);
            break;
        }
    }
    fh_unlock();
    return out;
}

/* ── The operations of an open FileHandle (#2209) ───────────────────────────
 * Each is one or more system calls on the descriptor, with nothing held
 * in the program between two calls: a write that failed is known when
 * write() returns, and close() has nothing left to lose.
 *
 * Each starts by clearing this thread's last file error and checking that
 * the descriptor is still registered under the handle's stamp. A handle
 * that was closed fails with IRON_ERR_IO_CLOSED (IOError.Closed) without
 * the call being made: the number may be another file's by now. A read
 * through a handle opened for writing and a write or a truncate through
 * one opened for reading (`need`) fail as the system fails them (EBADF),
 * also without the call: the systems agree on refusing them and not on
 * the number they refuse them with. */
#define FH_NEED_NOTHING 0
#define FH_NEED_READ    1
#define FH_NEED_WRITE   2

#ifdef _WIN32
/* Windows has no read or write at an offset that leaves the position
 * alone: the positional calls move it and put it back. So that a task
 * that reads through the same file meanwhile does not see the moved
 * position, every operation on a regular file holds a lock chosen by the
 * descriptor number for its duration. A pipe or a device has no position
 * and takes no lock: a read that waits there holds up nothing. */
#define FH_POSITION_LOCKS 64
static SRWLOCK g_fh_position[FH_POSITION_LOCKS];   /* zero is SRWLOCK_INIT */
#endif

/* The operation that began with fh_begin is over. */
static void fh_end(int fd) {
    bool close_now = false;
#ifdef _WIN32
    bool locked = false;
#endif
    fh_lock();
    FhEntry *entry = &g_fh[fd];
#ifdef _WIN32
    locked = entry->regular;
#endif
    if (--entry->busy == 0 && entry->closing) {
        entry->closing = false;
        close_now = true;
    }
    fh_unlock();
#ifdef _WIN32
    if (locked) ReleaseSRWLockExclusive(&g_fh_position[fd % FH_POSITION_LOCKS]);
    if (close_now) _close(fd);
#else
    if (close_now) close(fd);
#endif
}

/* Starts an operation: true with the descriptor, and then fh_end is owed;
 * false with the last file error set. */
static bool fh_begin(int64_t fd, int64_t stamp, int need, int *out_fd, int *out_mode) {
    iron_io_error_set(0, 0, 0);
    bool open_here = false;
    bool allowed = false;
    bool regular = false;
    int mode = IRON_FH_READ_WRITE;
    if (fd >= 0 && stamp != 0) {
        fh_lock();
        if ((uint64_t)fd < (uint64_t)g_fh_cap && g_fh[fd].stamp == stamp) {
            open_here = true;
            mode = g_fh[fd].mode;
            regular = g_fh[fd].regular;
            allowed = !((need == FH_NEED_READ && mode != IRON_FH_READ &&
                         mode != IRON_FH_READ_WRITE) ||
                        (need == FH_NEED_WRITE && mode == IRON_FH_READ));
            if (allowed) g_fh[fd].busy++;
        }
        fh_unlock();
    }
    if (!open_here) {
        iron_io_error_set(IRON_ERR_IO_CLOSED, EBADF, 0);
        return false;
    }
    if (!allowed) {
        iron_io_error_set(IRON_ERR_IO_OTHER, EBADF, 0);
        return false;
    }
#ifdef _WIN32
    if (regular) AcquireSRWLockExclusive(&g_fh_position[fd % FH_POSITION_LOCKS]);
#else
    (void)regular;
#endif
    *out_fd = (int)fd;
    if (out_mode) *out_mode = mode;
    return true;
}

/* The failure of an operation on an open file. The kinds that speak of a
 * path (not found, invalid, a directory) are for opening one: here only
 * a refusal and a full device keep their kind, and the rest is the
 * system's number and message. */
static void fh_fail(int saved, int64_t count) {
    int64_t kind = iron_io_error_kind(saved);
    if (kind != IRON_ERR_IO_PERMISSION && kind != IRON_ERR_IO_DISK_FULL) kind = IRON_ERR_IO_OTHER;
    iron_io_error_set(kind, saved, count);
}

/* One read() of at most `room` bytes at the position, or at `offset` when
 * it is not negative (without moving the position). Returns the bytes
 * read, 0 at the end, -1 with errno set. */
static int64_t fh_read_some(int fd, char *into, size_t room, int64_t offset) {
    IRON_MAY_BLOCK
#ifdef _WIN32
    unsigned int ask = room > (size_t)(1u << 30) ? (1u << 30) : (unsigned int)room;
    if (offset < 0) return (int64_t)_read(fd, into, ask);
    /* No pread: read at the offset and put the position back. A handle
     * belongs to one task, so nothing else moves it in between. */
    long long before = _lseeki64(fd, 0, SEEK_CUR);
    if (before < 0) return -1;
    if (_lseeki64(fd, (long long)offset, SEEK_SET) < 0) return -1;
    int got = _read(fd, into, ask);
    int saved = errno;
    if (_lseeki64(fd, before, SEEK_SET) < 0 && got >= 0) return -1;
    errno = saved;
    return (int64_t)got;
#else
    size_t ask = room > (size_t)(1u << 30) ? (size_t)(1u << 30) : room;
    for (;;) {
        ssize_t got = offset < 0 ? read(fd, into, ask)
                                 : pread(fd, into, ask, (off_t)offset);
        if (got < 0 && errno == EINTR) continue;
        return (int64_t)got;
    }
#endif
}

/* The most bytes one String holds (its length is a 32-bit field). */
#define FH_STRING_MAX_BYTES ((uint64_t)UINT32_MAX - 1)

/* The bytes left between `from` and the end of a regular file, and whether
 * the descriptor is a regular file at all. `from` < 0: from the position. */
static bool fh_regular_left(int fd, int64_t from, uint64_t *left) {
    *left = 0;
#ifdef _WIN32
    struct _stat64 info;
    if (_fstat64(fd, &info) != 0 || !(info.st_mode & _S_IFREG)) return false;
    long long at = from < 0 ? _lseeki64(fd, 0, SEEK_CUR) : (long long)from;
#else
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) return false;
    off_t at = from < 0 ? lseek(fd, 0, SEEK_CUR) : (off_t)from;
#endif
    if (at < 0) return true;
    if ((int64_t)info.st_size > (int64_t)at) *left = (uint64_t)info.st_size - (uint64_t)at;
    return true;
}

/* read (offset < 0) and read_at. On a regular file the piece is max_bytes
 * long unless the file ends first: the size the system reports is only
 * the first guess (a /proc file reports 0, a file may grow), so reading
 * goes on until the piece is full or a read finds the end. On anything
 * else (a pipe, a FIFO, a terminal) the piece is what one read gives:
 * waiting for more could wait for ever. */
static Iron_String fh_read_open(int fd, int64_t offset, int64_t max_bytes);

static Iron_String fh_read(int64_t fd64, int64_t stamp, int64_t offset, int64_t max_bytes) {
    int fd;
    if (!fh_begin(fd64, stamp, FH_NEED_READ, &fd, NULL)) return iron_string_from_cstr("", 0);
    Iron_String piece = fh_read_open(fd, offset, max_bytes);
    fh_end(fd);
    return piece;
}

static Iron_String fh_read_open(int fd, int64_t offset, int64_t max_bytes) {
    uint64_t limit = (uint64_t)max_bytes;
    if (limit > FH_STRING_MAX_BYTES) limit = FH_STRING_MAX_BYTES;
    if (limit == 0) return iron_string_from_cstr("", 0);
#ifndef _WIN32
    if (offset >= 0 && (int64_t)(off_t)offset != offset) {
        fh_fail(EOVERFLOW, 0);
        return iron_string_from_cstr("", 0);
    }
#endif
    uint64_t left = 0;
    bool regular = fh_regular_left(fd, offset, &left);
    size_t cap;
    if (regular) {
        cap = (size_t)(left < limit ? left : limit);
        if (cap == 0) cap = (size_t)(limit < 4096 ? limit : 4096);
    } else {
        cap = (size_t)(limit < 65536 ? limit : 65536);
    }

    /* The piece is built in place in a String (a String must not move
     * between its allocation and its seal, so a wider one is made in the
     * other slot and the roles are swapped). */
    Iron_String slot[2];
    int cur = 0;
    char *bytes = NULL;
    iron_string_alloc_bytes(&slot[cur], cap, &bytes);
    size_t length = 0;
    for (;;) {
        int64_t at = offset < 0 ? -1 : offset + (int64_t)length;
        if (offset >= 0 && at < offset) break;   /* past the largest offset */
        char one = 0;
        bool probing = false;
        int64_t got;
        if (length == cap) {
            if (!regular || (uint64_t)cap >= limit) break;
            /* The String is full and the piece may be longer: the guess
             * was the size the system reported. Usually this is the end
             * of the file, so one byte is asked for before a wider String
             * is made: a piece is not held twice to learn that. */
            probing = true;
            got = fh_read_some(fd, &one, 1, at);
        } else {
            got = fh_read_some(fd, bytes + length, cap - length, at);
        }
        if (got < 0) {
            int saved = errno;
            /* An offset past what the file system can hold is past the
             * end of every file there. */
            if (regular && offset >= 0 && length == 0 &&
                (saved == EINVAL || saved == EOVERFLOW || saved == EFBIG)) break;
            iron_string_release(&slot[cur]);
            fh_fail(saved, 0);
            return iron_string_from_cstr("", 0);
        }
        if (got == 0) break;
        if (probing) {
            uint64_t wider = (uint64_t)cap * 2;
            if (wider > limit) wider = limit;
            char *wider_bytes = NULL;
            iron_string_alloc_bytes(&slot[1 - cur], (size_t)wider, &wider_bytes);
            memcpy(wider_bytes, bytes, length);
            wider_bytes[length] = one;
            iron_string_release(&slot[cur]);
            cur = 1 - cur;
            bytes = wider_bytes;
            cap = (size_t)wider;
        }
        length += (size_t)got;
        if (!regular) break;
    }
    iron_string_seal_bytes(&slot[cur], length);
    return slot[cur];
}

/* read_into and read_into_at (offset >= 0): the rules of read, into the
 * program's own bytes. */
static int64_t fh_read_into(int64_t fd64, int64_t stamp, int64_t offset, Iron_View_uint8_t out) {
    int fd;
    if (!fh_begin(fd64, stamp, FH_NEED_READ, &fd, NULL)) return 0;
#ifndef _WIN32
    if (offset >= 0 && (int64_t)(off_t)offset != offset) {
        fh_fail(EOVERFLOW, 0);
        fh_end(fd);
        return 0;
    }
#endif
    uint64_t left = 0;
    bool regular = fh_regular_left(fd, offset, &left);
    int64_t length = 0;
    while (length < out.len) {
        if (offset > INT64_MAX - length) break;   /* past the largest offset */
        int64_t at = offset < 0 ? -1 : offset + length;
        int64_t got = fh_read_some(fd, (char *)out.ptr + length, (size_t)(out.len - length), at);
        if (got < 0) {
            int saved = errno;
            /* As read_at: an offset past what the file system can hold is
             * past the end of every file there. */
            if (regular && offset >= 0 && length == 0 &&
                (saved == EINVAL || saved == EOVERFLOW || saved == EFBIG)) break;
            fh_fail(saved, 0);
            length = 0;
            break;
        }
        length += got;
        if (got == 0 || !regular) break;
    }
    fh_end(fd);
    return length;
}

int64_t Iron_filehandle__read_into(int64_t fd, int64_t stamp, Iron_View_uint8_t out) {
    return fh_read_into(fd, stamp, -1, out);
}

int64_t Iron_filehandle__read_into_at(int64_t fd, int64_t stamp, int64_t offset,
                                      Iron_View_uint8_t out) {
    if (offset < 0) iron_panic_filehandle_argument("read_into_at", "offset", offset);
    return fh_read_into(fd, stamp, offset, out);
}

Iron_String Iron_filehandle__read(int64_t fd, int64_t stamp, int64_t max_bytes) {
    if (max_bytes < 0) iron_panic_filehandle_argument("read", "max_bytes", max_bytes);
    return fh_read(fd, stamp, -1, max_bytes);
}

Iron_String Iron_filehandle__read_at(int64_t fd, int64_t stamp, int64_t offset,
                                     int64_t max_bytes) {
    if (offset < 0) iron_panic_filehandle_argument("read_at", "offset", offset);
    if (max_bytes < 0) iron_panic_filehandle_argument("read_at", "max_bytes", max_bytes);
    return fh_read(fd, stamp, offset, max_bytes);
}

/* write (offset < 0) and write_at: all of the bytes, in as many write()
 * calls as the system needs. When it stops, the last file error holds the
 * number of bytes that reached the file before (IOError.DiskFull keeps
 * it). Returns 0, or the kind of the failure. */
static int64_t fh_write_open(int fd, int64_t offset, Iron_String data);

static int64_t fh_write(int64_t fd64, int64_t stamp, int64_t offset, Iron_String data,
                        bool positional) {
    int fd, mode;
    if (!fh_begin(fd64, stamp, FH_NEED_WRITE, &fd, &mode)) return iron_io_error_code();
    if (positional && mode == IRON_FH_APPEND) iron_panic_filehandle_append();
    int64_t result = fh_write_open(fd, offset, data);
    fh_end(fd);
    return result;
}

static int64_t fh_write_open(int fd, int64_t offset, Iron_String data) {
    IRON_MAY_BLOCK
    const char *bytes = iron_string_cstr(&data);
    size_t length = iron_string_byte_len(&data);
    size_t done = 0;
#ifndef _WIN32
    if (offset >= 0 && (int64_t)(off_t)offset != offset) {
        fh_fail(EOVERFLOW, 0);
        return iron_io_error_code();
    }
#endif
    while (done < length) {
        size_t ask = length - done;
        if (ask > (size_t)(1u << 30)) ask = (size_t)(1u << 30);
#ifdef _WIN32
        int put;
        if (offset < 0) {
            put = _write(fd, bytes + done, (unsigned int)ask);
        } else {
            long long before = _lseeki64(fd, 0, SEEK_CUR);
            if (before < 0 ||
                _lseeki64(fd, (long long)offset + (long long)done, SEEK_SET) < 0) {
                put = -1;
            } else {
                put = _write(fd, bytes + done, (unsigned int)ask);
                int saved = errno;
                if (_lseeki64(fd, before, SEEK_SET) < 0 && put >= 0) put = -1;
                else errno = saved;
            }
        }
#else
        ssize_t put = offset < 0
            ? write(fd, bytes + done, ask)
            : pwrite(fd, bytes + done, ask, (off_t)(offset + (int64_t)done));
        if (put < 0 && errno == EINTR) continue;
#endif
        if (put < 0) {
            fh_fail(errno, (int64_t)done);
            return iron_io_error_code();
        }
        if (put == 0) {
            /* Nothing was taken and no error was given: no room. */
            fh_fail(ENOSPC, (int64_t)done);
            return iron_io_error_code();
        }
        done += (size_t)put;
    }
    return 0;
}

int64_t Iron_filehandle__write(int64_t fd, int64_t stamp, Iron_String data) {
    return fh_write(fd, stamp, -1, data, false);
}

/* write_at on a handle opened for appending has no meaning every system
 * agrees on (Linux appends whatever the offset, others honour it), and
 * the program asked for both in its own text: it stops. */
int64_t Iron_filehandle__write_at(int64_t fd, int64_t stamp, int64_t offset,
                                  Iron_String data) {
    if (offset < 0) iron_panic_filehandle_argument("write_at", "offset", offset);
    return fh_write(fd, stamp, offset, data, true);
}

/* sync: returns once the system reports the file's bytes on the device.
 * macOS's fsync leaves them in the drive's cache; F_FULLFSYNC is the call
 * that waits for the drive, where the file system has it. */
int64_t Iron_filehandle__sync(int64_t fd64, int64_t stamp) {
    IRON_MAY_BLOCK
    int fd;
    if (!fh_begin(fd64, stamp, FH_NEED_NOTHING, &fd, NULL)) return iron_io_error_code();
    int result;
#ifdef _WIN32
    result = _commit(fd);
#else
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    do { result = fcntl(fd, F_FULLFSYNC); } while (result < 0 && errno == EINTR);
    if (result < 0)
#endif
    do { result = fsync(fd); } while (result < 0 && errno == EINTR);
#endif
    if (result != 0) fh_fail(errno, 0);
    fh_end(fd);
    return result != 0 ? iron_io_error_code() : 0;
}

/* truncate: the file is `size` bytes long afterwards; what is added reads
 * as zero bytes. The position does not move. */
int64_t Iron_filehandle__truncate(int64_t fd64, int64_t stamp, int64_t size) {
    IRON_MAY_BLOCK
    if (size < 0) iron_panic_filehandle_argument("truncate", "size", size);
    int fd;
    if (!fh_begin(fd64, stamp, FH_NEED_WRITE, &fd, NULL)) return iron_io_error_code();
    int failed = 0;
#ifdef _WIN32
    long long before = _lseeki64(fd, 0, SEEK_CUR);
    failed = _chsize_s(fd, (long long)size);
    if (failed == 0 && before >= 0) (void)_lseeki64(fd, before, SEEK_SET);
#else
    if ((int64_t)(off_t)size != size) {
        failed = EFBIG;
    } else {
        int result;
        do { result = ftruncate(fd, (off_t)size); } while (result < 0 && errno == EINTR);
        if (result != 0) failed = errno ? errno : EIO;
    }
#endif
    if (failed != 0) fh_fail(failed, 0);
    fh_end(fd);
    return failed != 0 ? iron_io_error_code() : 0;
}

/* seek: the position is `offset` bytes from the start. A position past
 * the end is allowed, as the system allows it: a read there finds the
 * end, a write there extends the file. */
int64_t Iron_filehandle__seek(int64_t fd64, int64_t stamp, int64_t offset) {
    if (offset < 0) iron_panic_filehandle_argument("seek", "offset", offset);
    int fd;
    if (!fh_begin(fd64, stamp, FH_NEED_NOTHING, &fd, NULL)) return iron_io_error_code();
    int failed = 0;
#ifdef _WIN32
    if (_lseeki64(fd, (long long)offset, SEEK_SET) < 0) failed = errno ? errno : EIO;
#else
    if ((int64_t)(off_t)offset != offset) failed = EOVERFLOW;
    else if (lseek(fd, (off_t)offset, SEEK_SET) < 0) failed = errno ? errno : EIO;
#endif
    if (failed != 0) fh_fail(failed, 0);
    fh_end(fd);
    return failed != 0 ? iron_io_error_code() : 0;
}

/* position: the bytes between the start and the position; -1 with the
 * last file error set when the file has none (a pipe). */
int64_t Iron_filehandle__position(int64_t fd64, int64_t stamp) {
    int fd;
    if (!fh_begin(fd64, stamp, FH_NEED_NOTHING, &fd, NULL)) return -1;
#ifdef _WIN32
    long long at = _lseeki64(fd, 0, SEEK_CUR);
#else
    off_t at = lseek(fd, 0, SEEK_CUR);
#endif
    if (at < 0) fh_fail(errno, 0);
    fh_end(fd);
    return at < 0 ? -1 : (int64_t)at;
}

/* Locks on a range of bytes (#3713). They belong to the open file, not to
 * the process: the older fcntl locks of POSIX are dropped when the process
 * closes any descriptor of the file, and do not exclude two handles of one
 * program. Linux and macOS have open-file-description locks, which exclude
 * the older kind as well; Windows has only locks of an open file. A lock
 * ends with the file: the system drops it when the descriptor is closed. */
#define FH_LOCK_SHARED    0
#define FH_LOCK_EXCLUSIVE 1
#define FH_LOCK_NONE      2

#ifdef _WIN32
/* 1: done, 0: another open file holds a lock there, -1: errno is set. */
static int fh_lock_range(int fd, int64_t offset, int64_t length, int how) {
    HANDLE file = (HANDLE)_get_osfhandle(fd);
    if (file == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    OVERLAPPED at;
    memset(&at, 0, sizeof at);
    at.Offset = (DWORD)((uint64_t)offset & 0xffffffffu);
    at.OffsetHigh = (DWORD)((uint64_t)offset >> 32);
    DWORD low = (DWORD)((uint64_t)length & 0xffffffffu);
    DWORD high = (DWORD)((uint64_t)length >> 32);
    if (how == FH_LOCK_NONE) {
        if (UnlockFileEx(file, 0, low, high, &at)) return 1;
        if (GetLastError() == ERROR_NOT_LOCKED) return 1;
    } else {
        DWORD flags = LOCKFILE_FAIL_IMMEDIATELY;
        if (how == FH_LOCK_EXCLUSIVE) flags |= LOCKFILE_EXCLUSIVE_LOCK;
        if (LockFileEx(file, flags, 0, low, high, &at)) return 1;
        DWORD why = GetLastError();
        if (why == ERROR_LOCK_VIOLATION || why == ERROR_IO_PENDING) return 0;
    }
    errno = GetLastError() == ERROR_ACCESS_DENIED ? EACCES : EIO;
    return -1;
}

static int fh_range_is_locked(int fd, int64_t offset, int64_t length) {
    int got = fh_lock_range(fd, offset, length, FH_LOCK_EXCLUSIVE);
    if (got < 0) return -1;
    if (got == 0) return 1;
    return fh_lock_range(fd, offset, length, FH_LOCK_NONE) < 0 ? -1 : 0;
}
#elif defined(F_OFD_SETLK) && defined(F_OFD_GETLK)
static bool fh_flock(struct flock *lock, int64_t offset, int64_t length, short type) {
    memset(lock, 0, sizeof *lock);     /* l_pid has to be 0 */
    lock->l_type = type;
    lock->l_whence = SEEK_SET;
    lock->l_start = (off_t)offset;
    lock->l_len = (off_t)length;
    if ((int64_t)lock->l_start == offset && (int64_t)lock->l_len == length) return true;
    errno = EOVERFLOW;
    return false;
}

static int fh_lock_range(int fd, int64_t offset, int64_t length, int how) {
    struct flock lock;
    short type = how == FH_LOCK_NONE ? F_UNLCK : how == FH_LOCK_SHARED ? F_RDLCK : F_WRLCK;
    if (!fh_flock(&lock, offset, length, type)) return -1;
    int result;
    do { result = fcntl(fd, F_OFD_SETLK, &lock); } while (result < 0 && errno == EINTR);
    if (result == 0) return 1;
    if (how != FH_LOCK_NONE && (errno == EAGAIN || errno == EACCES)) return 0;
    return -1;
}

static int fh_range_is_locked(int fd, int64_t offset, int64_t length) {
    struct flock lock;
    if (!fh_flock(&lock, offset, length, F_WRLCK)) return -1;
    int result;
    do { result = fcntl(fd, F_OFD_GETLK, &lock); } while (result < 0 && errno == EINTR);
    if (result < 0) return -1;
    return lock.l_type != F_UNLCK;
}
#else
/* A system without them: an error, never a lock that does not hold. */
static int fh_lock_range(int fd, int64_t offset, int64_t length, int how) {
    (void)fd; (void)offset; (void)length; (void)how;
    errno = ENOSYS;
    return -1;
}

static int fh_range_is_locked(int fd, int64_t offset, int64_t length) {
    return fh_lock_range(fd, offset, length, FH_LOCK_NONE);
}
#endif

static void fh_check_range(const char *operation, int64_t offset, int64_t length) {
    if (offset < 0) iron_panic_filehandle_argument(operation, "offset", offset);
    if (length < 0) iron_panic_filehandle_argument(operation, "length", length);
}

static int64_t fh_lock_result(int fd, int result) {
    if (result < 0) fh_fail(errno, 0);
    fh_end(fd);
    return result;
}

/* try_lock and try_lock_shared: 1 the lock is held, 0 another open file is
 * in the way, -1 with the last file error set. No bytes: nothing to take. */
int64_t Iron_filehandle__try_lock_range(int64_t fd64, int64_t stamp, int64_t offset,
                                        int64_t length, bool shared) {
    fh_check_range(shared ? "try_lock_shared" : "try_lock", offset, length);
    int fd;
    if (!fh_begin(fd64, stamp, FH_NEED_NOTHING, &fd, NULL)) return -1;
    int how = shared ? FH_LOCK_SHARED : FH_LOCK_EXCLUSIVE;
    return fh_lock_result(fd, length == 0 ? 1 : fh_lock_range(fd, offset, length, how));
}

int64_t Iron_filehandle__unlock_range(int64_t fd64, int64_t stamp, int64_t offset,
                                      int64_t length) {
    fh_check_range("unlock", offset, length);
    int fd;
    if (!fh_begin(fd64, stamp, FH_NEED_NOTHING, &fd, NULL)) return -1;
    return fh_lock_result(fd, length == 0 ? 1 : fh_lock_range(fd, offset, length, FH_LOCK_NONE));
}

int64_t Iron_filehandle__range_is_locked(int64_t fd64, int64_t stamp, int64_t offset,
                                         int64_t length) {
    fh_check_range("is_locked", offset, length);
    int fd;
    if (!fh_begin(fd64, stamp, FH_NEED_NOTHING, &fd, NULL)) return -1;
    return fh_lock_result(fd, length == 0 ? 0 : fh_range_is_locked(fd, offset, length));
}

/* size: the size of the file now; -1 with the last file error set. */
int64_t Iron_filehandle__size(int64_t fd64, int64_t stamp) {
    int fd;
    if (!fh_begin(fd64, stamp, FH_NEED_NOTHING, &fd, NULL)) return -1;
#ifdef _WIN32
    struct _stat64 info;
    bool failed = _fstat64(fd, &info) != 0;
#else
    struct stat info;
    bool failed = fstat(fd, &info) != 0;
#endif
    if (failed) fh_fail(errno, 0);
    fh_end(fd);
    return failed ? -1 : (int64_t)info.st_size;
}

/* LineReader (stdlib/filehandle.iron): where the line that starts at byte
 * `from` of `text` ends. */
int64_t Iron_linereader__newline_at(Iron_String text, int64_t from) {
    size_t length = iron_string_byte_len(&text);
    if (from < 0 || (uint64_t)from >= (uint64_t)length) return -1;
    const char *bytes = iron_string_cstr(&text);
    const char *found = (const char *)memchr(bytes + from, '\n', length - (size_t)from);
    return found ? (int64_t)(found - bytes) : -1;
}

/* ── Threads and locks ──────────────────────────────────────────────────── */

/* ── Waiting for another thread without keeping the processor (iron_spin.h) ─
 * A holder that is running gives a lock back within the pauses. One that is
 * not running needs a processor: a yield gives it this one when it is ready
 * to run here, and a sleep does so whatever processor or priority it has
 * (between threads of a real-time policy a yield never lets a lower priority
 * run). */
#define IRON_SPIN_PAUSES 64u
#define IRON_SPIN_YIELDS 16u

static bool sched_spin(void);

void iron_spin_wait(unsigned *round) {
    if (sched_spin()) return;   /* the thread that holds the lock runs now */
    unsigned r = *round;
    if (r < IRON_SPIN_PAUSES) {
        *round = r + 1;
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ volatile("yield");
#endif
        return;
    }
    if (r < IRON_SPIN_PAUSES + IRON_SPIN_YIELDS) {
        *round = r + 1;
#ifdef _WIN32
        Sleep(0);
#else
        sched_yield();
#endif
        return;
    }
    /* 50 us, twice as long each time, 800 us at most. */
    unsigned step = r - IRON_SPIN_PAUSES - IRON_SPIN_YIELDS;
    if (step < 4) *round = r + 1;
#ifdef _WIN32
    Sleep(1);
#else
    struct timespec t = { 0, 50000L << step };
    int err = errno;
    nanosleep(&t, NULL);    /* a signal only ends this step early */
    errno = err;
#endif
}

void iron_spin_lock_slow(iron_spin_t *l) {
    unsigned round = 0;
    do {
        /* Waiting reads the lock and does not write it: the thread that
         * gives it back does not compete with the ones that wait. */
        while (atomic_load_explicit(&l->held, memory_order_relaxed)) iron_spin_wait(&round);
    } while (atomic_exchange_explicit(&l->held, true, memory_order_acquire));
}

void iron_once(iron_once_t *once, void (*fn)(void)) {
    int expected = 0;
    if (atomic_compare_exchange_strong(&once->state, &expected, 1)) {
        fn();
        IRON_HB_BEFORE(&once->state);
        atomic_store_explicit(&once->state, 2, memory_order_release);
        return;
    }
    unsigned round = 0;
    while (atomic_load_explicit(&once->state, memory_order_acquire) != 2) iron_spin_wait(&round);
    IRON_HB_AFTER(&once->state);
}

/* ── A lock taken again by the thread that holds it ────────────────────────
 * A Mutex, or an RWLock held for writing, taken again by the same thread
 * would wait for itself forever (a POSIX rwlock fails with EDEADLK). A
 * Mutex (Iron_mutex_lock) and a Windows rwlock record the holder's OS
 * thread id while it holds the lock; only the holder stores its own id, so
 * a relaxed read by any thread finds its own id there exactly when it
 * holds the lock. */
void iron_panic_lock_reentry(const char *kind) {
    fflush(stdout);
    fprintf(stderr, "iron: panic: %s lock already held by this thread\n", kind);
    fflush(stderr);
    abort();
}

void iron_panic_lock_failed(const char *kind, const char *what, int code) {
    fflush(stdout);
    fprintf(stderr, "iron: panic: %s %s failed: %s (%d)\n", kind, what, strerror(code), code);
    fflush(stderr);
    abort();
}

/* The system refused a new thread (#1878). `code` is what
 * iron_thread_create returned: an errno of pthread_create, or the
 * GetLastError of CreateThread. `kind` is "task" for a bound spawn and
 * "pool" for a worker of a pool, and `name` is the name the program gave
 * it. The text is
 *   iron: cannot start a thread: <system message> (error <code>)
 *     <kind>: <name>
 * It is not a panic: the program did nothing wrong, and it is not out of
 * memory, which is what this condition used to be reported as. */
void iron_thread_start_message(char *buf, size_t cap, const char *kind,
                               const char *name, int code) {
    char text[256];
#ifdef _WIN32
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, (DWORD)code, 0, text, (DWORD)sizeof(text), NULL);
    while (n > 0 && (text[n - 1] == '\r' || text[n - 1] == '\n' ||
                     text[n - 1] == ' ' || text[n - 1] == '.')) n--;
    text[n] = 0;
    if (n == 0) snprintf(text, sizeof(text), "unknown error");
#else
    snprintf(text, sizeof(text), "%s", strerror(code));
#endif
    int used = snprintf(buf, cap, "iron: cannot start a thread: %s (error %d)\n", text, code);
    if (name && *name && used > 0 && (size_t)used < cap) {
        snprintf(buf + used, cap - (size_t)used, "  %s: %s\n", kind, name);
    }
}

void iron_thread_start_failed(const char *kind, const char *name, int code) {
    char msg[640];
    iron_thread_start_message(msg, sizeof(msg), kind, name, code);
    fflush(stdout);
    fputs(msg, stderr);
    fflush(stderr);
    abort();
}

bool iron_sched_on;

/* What this thread was last called: naming it is a system call, and the
 * tasks a pool's worker runs one after another often have one name. */
static _Thread_local iron_thread_name_t t_name;

void iron_thread_get_name(iron_thread_name_t *out) { *out = t_name; }

/* False when it is called that already. */
static bool thread_name_changes(const char *name) {
    size_t n = strlen(name);
    if (n >= sizeof(t_name.text)) n = sizeof(t_name.text) - 1;
    if (memcmp(t_name.text, name, n) == 0 && t_name.text[n] == 0) return false;
    memcpy(t_name.text, name, n);
    t_name.text[n] = 0;
    return true;
}

#ifdef _WIN32

/* A schedule chosen by a seed is not there on Windows yet: a program that is
 * asked for one says so, and does not run in an order nobody chose. */
void iron_sched_init_from_env(void) {
    const char *text = getenv("IRON_SCHEDULE");
    if (!text || !*text) return;
    fprintf(stderr, "iron: IRON_SCHEDULE is not supported on Windows\n");
    exit(2);
}
void iron_sched_point_slow(void) {}
void iron_sched_why_slow(const char *what, const char *name) { (void)what; (void)name; }
void iron_sched_refuse_slow(const char *what) { (void)what; }
bool iron_sched_sleep_ns(int64_t ns) { (void)ns; return false; }
bool iron_sched_clock(bool wall, uint64_t *ns) { (void)wall; (void)ns; return false; }
static bool sched_spin(void) { return false; }

_Static_assert(sizeof(CRITICAL_SECTION) <= sizeof(((iron_mutex_t *)0)->opaque), "iron_mutex_t storage");
_Static_assert(sizeof(CONDITION_VARIABLE) <= sizeof(((iron_cond_t *)0)->opaque), "iron_cond_t storage");
_Static_assert(sizeof(SRWLOCK) + sizeof(uint64_t) <= sizeof(((iron_rwlock_t *)0)->opaque), "iron_rwlock_t storage");
_Static_assert(sizeof(HANDLE) <= sizeof(uintptr_t), "iron_thread_t storage");

#define MUTEX(m)  ((CRITICAL_SECTION *)(m)->opaque)
#define COND(c)   ((CONDITION_VARIABLE *)(c)->opaque)
#define RWLOCK(l) ((SRWLOCK *)(l)->opaque)

/* An SRW lock taken again by the thread holding it for writing deadlocks
 * without a word, so the writer's id is kept in the last 8 bytes of the
 * rwlock storage, past the SRWLOCK, and checked before each acquire. */
#define RWLOCK_WRITER(l) ((_Atomic uint64_t *)((l)->opaque + sizeof((l)->opaque) - sizeof(uint64_t)))

static void rwlock_reentry(const char *how) {
    char kind[64];
    snprintf(kind, sizeof(kind), "RWLock %s", how);
    iron_panic_lock_reentry(kind);
}
static uint64_t rwlock_check_writer(iron_rwlock_t *l, const char *how) {
    uint64_t self = iron_thread_os_id();
    if (atomic_load_explicit(RWLOCK_WRITER(l), memory_order_relaxed) == self)
        rwlock_reentry(how);
    return self;
}

typedef struct { void *(*fn)(void *); void *arg; } iron_thread_start;
static DWORD WINAPI iron_thread_proc(void *p) {
    iron_thread_start *t = (iron_thread_start *)p;
    void *(*fn)(void *) = t->fn;
    void *arg = t->arg;
    free(t);
    fn(arg);
    iron_stack_thread_exit();   /* its scope table and cached slots go back */
    return 0;
}
uint64_t iron_thread_os_id(void) { return (uint64_t)GetCurrentThreadId(); }

/* iron_thread_adopt (iron_runtime.h): a fiber-local slot whose callback
 * runs when the thread exits. */
static DWORD s_adopt_slot = FLS_OUT_OF_INDEXES;
static _Thread_local bool t_adopted;
static void WINAPI adopt_exit(void *v) {
    (void)v;
    iron_stack_thread_exit();
}
bool iron_thread_adopt(void) {
    if (t_adopted) return true;
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    if (s_adopt_slot == FLS_OUT_OF_INDEXES) s_adopt_slot = FlsAlloc(adopt_exit);
    DWORD slot = s_adopt_slot;
    ReleaseSRWLockExclusive(&lock);
    t_adopted = slot != FLS_OUT_OF_INDEXES && FlsSetValue(slot, (void *)1);
    return t_adopted;
}

void iron_thread_set_name(const char *name) {
    if (!name || !thread_name_changes(name)) return;
    /* SetThreadDescription is Windows 10 1607 and later: looked up, so
     * older systems still run the program. */
    typedef HRESULT (WINAPI *set_desc_fn)(HANDLE, PCWSTR);
    HMODULE k = GetModuleHandleW(L"kernel32.dll");
    set_desc_fn set_desc = k ? (set_desc_fn)(void (*)(void))GetProcAddress(k, "SetThreadDescription")
                             : NULL;
    if (!set_desc) return;
    wchar_t wide[128];
    if (MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 128) <= 0) return;
    wide[127] = 0;
    set_desc(GetCurrentThread(), wide);
}

int iron_thread_create(iron_thread_t *t, void *(*fn)(void *), void *arg) {
    /* A failure is reported as the system's error number (never 0), which
     * iron_thread_start_failed turns into its message (#1878). */
    iron_thread_start *start = (iron_thread_start *)malloc(sizeof(*start));
    if (!start) return (int)ERROR_NOT_ENOUGH_MEMORY;
    start->fn = fn;
    start->arg = arg;
    HANDLE h = CreateThread(NULL, IRON_THREAD_STACK_SIZE, iron_thread_proc, start,
                            STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!h) {
        DWORD err = GetLastError();
        free(start);
        return err != 0 ? (int)err : (int)ERROR_GEN_FAILURE;
    }
    t->handle = (uintptr_t)h;
    return 0;
}
int iron_thread_join(iron_thread_t t) {
    HANDLE h = (HANDLE)t.handle;
    DWORD rc = WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    return rc == WAIT_OBJECT_0 ? 0 : -1;
}
int iron_thread_detach(iron_thread_t t) { return CloseHandle((HANDLE)t.handle) ? 0 : -1; }
iron_thread_t iron_thread_self(void) { iron_thread_t t; t.handle = (uintptr_t)GetCurrentThreadId(); return t; }
bool iron_thread_equal(iron_thread_t a, iron_thread_t b) { return a.handle == b.handle; }

void iron_mutex_init(iron_mutex_t *m)    { InitializeCriticalSection(MUTEX(m)); }
void iron_mutex_lock(iron_mutex_t *m)    { EnterCriticalSection(MUTEX(m)); }
bool iron_mutex_try_lock(iron_mutex_t *m) { return TryEnterCriticalSection(MUTEX(m)) != 0; }
void iron_mutex_unlock(iron_mutex_t *m)  { LeaveCriticalSection(MUTEX(m)); }
void iron_mutex_destroy(iron_mutex_t *m) { DeleteCriticalSection(MUTEX(m)); }
void iron_cond_init(iron_cond_t *c)      { InitializeConditionVariable(COND(c)); }
void iron_cond_wait(iron_cond_t *c, iron_mutex_t *m) { SleepConditionVariableCS(COND(c), MUTEX(m), INFINITE); }
void iron_cond_signal(iron_cond_t *c)    { WakeConditionVariable(COND(c)); }
void iron_cond_broadcast(iron_cond_t *c) { WakeAllConditionVariable(COND(c)); }
void iron_cond_destroy(iron_cond_t *c)   { (void)c; }
void iron_rwlock_init(iron_rwlock_t *l) {
    /* (No rank, see iron_rwlock_set_rank: the storage may be reused.) */
    memset(l->opaque + sizeof(SRWLOCK), 0, sizeof(l->opaque) - sizeof(SRWLOCK));
    atomic_init(RWLOCK_WRITER(l), 0);
    InitializeSRWLock(RWLOCK(l));
}
void iron_rwlock_rdlock(iron_rwlock_t *l) {
    rwlock_check_writer(l, "read");
    AcquireSRWLockShared(RWLOCK(l));
}
void iron_rwlock_wrlock(iron_rwlock_t *l) {
    uint64_t self = rwlock_check_writer(l, "write");
    AcquireSRWLockExclusive(RWLOCK(l));
    atomic_store_explicit(RWLOCK_WRITER(l), self, memory_order_relaxed);
}
bool iron_rwlock_try_wrlock(iron_rwlock_t *l) {
    if (!TryAcquireSRWLockExclusive(RWLOCK(l))) return false;
    atomic_store_explicit(RWLOCK_WRITER(l), iron_thread_os_id(), memory_order_relaxed);
    return true;
}
void iron_rwlock_rdunlock(iron_rwlock_t *l) { ReleaseSRWLockShared(RWLOCK(l)); }
void iron_rwlock_wrunlock(iron_rwlock_t *l) {
    atomic_store_explicit(RWLOCK_WRITER(l), 0, memory_order_relaxed);
    ReleaseSRWLockExclusive(RWLOCK(l));
}
void iron_rwlock_destroy(iron_rwlock_t *l)  { (void)l; }

int iron_cond_timedwait_ms(iron_cond_t *cv, iron_mutex_t *lock, int timeout_ms) {
    if (timeout_ms < 0) timeout_ms = 0;
    BOOL ok = SleepConditionVariableCS(COND(cv), MUTEX(lock), (DWORD)timeout_ms);
    if (ok) return IRON_TIMEDWAIT_OK;
    if (GetLastError() == ERROR_TIMEOUT) return IRON_TIMEDWAIT_EXPIRED;
    return IRON_TIMEDWAIT_ERROR;
}

#else /* POSIX */

_Static_assert(sizeof(pthread_mutex_t) <= sizeof(((iron_mutex_t *)0)->opaque), "iron_mutex_t storage");
_Static_assert(sizeof(pthread_cond_t) <= sizeof(((iron_cond_t *)0)->opaque), "iron_cond_t storage");
_Static_assert(sizeof(pthread_rwlock_t) <= sizeof(((iron_rwlock_t *)0)->opaque), "iron_rwlock_t storage");
_Static_assert(sizeof(pthread_t) <= sizeof(uintptr_t), "iron_thread_t storage");

#define MUTEX(m)  ((pthread_mutex_t *)(m)->opaque)
#define COND(c)   ((pthread_cond_t *)(c)->opaque)
#define RWLOCK(l) ((pthread_rwlock_t *)(l)->opaque)

#if defined(__linux__)
int pthread_setname_np(pthread_t thread, const char *name);
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "runtime/iron_sched_impl.h"

/* Asked on every Mutex lock (the holder check), so each thread asks the
 * system once: on Linux it is a system call. A thread's id does not change
 * while it runs, and the runtime does not fork. */
uint64_t iron_thread_os_id(void) {
#ifdef IRON_TASKS_VIRTUAL
    /* Who holds a lock is a task, wherever it runs now. */
    if (iron_tl()->vt) return iron_tl()->id;
#endif
    static _Thread_local uint64_t cached;
    if (cached) return cached;
#if defined(__APPLE__)
    uint64_t id = 0;
    pthread_threadid_np(NULL, &id);
    cached = id;
#elif defined(__linux__)
    cached = (uint64_t)syscall(SYS_gettid);
#else
    cached = (uint64_t)(uintptr_t)pthread_self();
#endif
    return cached;
}

#ifdef IRON_TASKS_VIRTUAL
static bool task_set_name(const char *name);
static void os_slots_free(void);
#endif

void iron_thread_set_name(const char *name) {
    if (!name) return;
#ifdef IRON_TASKS_VIRTUAL
    if (task_set_name(name)) return;
#endif
    sched_set_name(name);
    if (!thread_name_changes(name)) return;
#if defined(__APPLE__)
    pthread_setname_np(t_name.text);
#elif defined(__linux__)
    char buf[16];   /* the kernel keeps 15 bytes and the terminator */
    size_t n = strlen(name);
    if (n > 15) n = 15;
    memcpy(buf, name, n);
    buf[n] = 0;
    pthread_setname_np(pthread_self(), buf);
#endif
}

/* iron_thread_adopt (iron_runtime.h): a thread-specific key whose
 * destructor runs when the thread exits. */
static pthread_key_t s_adopt_key;
static bool s_adopt_ok;
#ifdef IRON_TASKS_VIRTUAL
static IRON_OS_LOCAL(bool) t_adopted;
#else
static _Thread_local bool t_adopted;
#endif
static void adopt_exit(void *v) {
    (void)v;
    iron_stack_thread_exit();
#ifdef IRON_TASKS_VIRTUAL
    os_slots_free();
#endif
}
#ifdef __APPLE__
/* On macOS a thread's _Thread_local storage is itself freed by a key
 * destructor, of a key made when the program was loaded: it runs before
 * the destructor of the key above, which then finds the storage new and
 * empty and has no scope number to give back. A function registered with
 * _tlv_atexit runs when the thread exits, before that storage is freed
 * (it is how the destructor of a C++ thread_local runs). The key stays:
 * it reports the failures, and its destructor finds nothing left to do. */
extern void _tlv_atexit(void (*fn)(void *), void *arg);
#endif
bool iron_thread_adopt(void) {
    if (t_adopted) return true;
    if (!t_sched) atomic_store(&s_sched_foreign, true);
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    if (!s_adopt_ok) s_adopt_ok = pthread_key_create(&s_adopt_key, adopt_exit) == 0;
    bool ready = s_adopt_ok;
    pthread_mutex_unlock(&lock);
    t_adopted = ready && pthread_setspecific(s_adopt_key, (void *)1) == 0;
#ifdef __APPLE__
    if (t_adopted) _tlv_atexit(adopt_exit, NULL);
#endif
    return t_adopted;
}

typedef struct { void *(*fn)(void *); void *arg; SchedThread *sched; } iron_thread_start;

#ifdef __linux__
static void iron_thread_disable_stack_huge_pages(void) {
    pthread_attr_t attr;
    void *stack = NULL;
    size_t size = 0;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return;
    if (pthread_attr_getstack(&attr, &stack, &size) == 0)
        (void)madvise(stack, size, MADV_NOHUGEPAGE);
    pthread_attr_destroy(&attr);
}
#endif

static void *iron_thread_proc(void *p) {
    iron_thread_start *start = (iron_thread_start *)p;
    void *(*fn)(void *) = start->fn;
    void *arg = start->arg;
    SchedThread *sched = start->sched;
    free(start);
#ifdef __linux__
    /* A deep request occasionally made Linux back an 8 MB worker stack with
     * a 2 MB transparent huge page. The resulting RSS steps looked like a
     * leak and multiplied with the worker count. Stacks grow a page at a
     * time and gain nothing from THP, so keep their physical footprint
     * proportional to the pages actually touched. */
    iron_thread_disable_stack_huge_pages();
#endif
    sched_thread_begin(sched);
    /* Every runtime thread ends here, which gives back its stack scope
     * table number and its cached generation slots. */
    void *r = fn(arg);
    iron_stack_thread_exit();
#ifdef IRON_TASKS_VIRTUAL
    os_slots_free();
#endif
    sched_thread_end();
    return r;
}

int iron_thread_create(iron_thread_t *t, void *(*fn)(void *), void *arg) {
    /* A failure is reported as the system's error number (never 0), which
     * iron_thread_start_failed turns into its message (#1878). */
    iron_thread_start *start = (iron_thread_start *)malloc(sizeof(*start));
    if (!start) return ENOMEM;
    start->fn = fn;
    start->arg = arg;
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc != 0) { free(start); return rc; }
    pthread_attr_setstacksize(&attr, IRON_THREAD_STACK_SIZE);
    pthread_t th;
    SchedThread *sched = start->sched = sched_starts();
    rc = pthread_create(&th, &attr, iron_thread_proc, start);
    pthread_attr_destroy(&attr);
    if (rc != 0) { sched_started(sched, th, false); free(start); return rc; }
    memcpy(&t->handle, &th, sizeof(th));
    sched_started(sched, th, true);
    return 0;
}
static pthread_t iron_thread_native(iron_thread_t t) {
    pthread_t th;
    memcpy(&th, &t.handle, sizeof(th));
    return th;
}
int iron_thread_join(iron_thread_t t) {
    sched_join(iron_thread_native(t));
    return pthread_join(iron_thread_native(t), NULL);
}
int iron_thread_detach(iron_thread_t t) {
    sched_detach(iron_thread_native(t));
    return pthread_detach(iron_thread_native(t));
}
iron_thread_t iron_thread_self(void) {
    iron_thread_t t;
    t.handle = 0;
    pthread_t th = pthread_self();
    memcpy(&t.handle, &th, sizeof(th));
    return t;
}
bool iron_thread_equal(iron_thread_t a, iron_thread_t b) {
    return pthread_equal(iron_thread_native(a), iron_thread_native(b)) != 0;
}

#ifndef IRON_TASKS_VIRTUAL
void iron_mutex_init(iron_mutex_t *m)    { pthread_mutex_init(MUTEX(m), NULL); }
void iron_mutex_lock(iron_mutex_t *m)    { if (!sched_mutex_lock(MUTEX(m))) pthread_mutex_lock(MUTEX(m)); }
bool iron_mutex_try_lock(iron_mutex_t *m) {
    if (pthread_mutex_trylock(MUTEX(m)) != 0) return false;
    if (iron_sched_on && t_sched) sched_holds(t_sched, MUTEX(m), true);
    return true;
}
void iron_mutex_unlock(iron_mutex_t *m)  { if (!sched_mutex_unlock(MUTEX(m))) pthread_mutex_unlock(MUTEX(m)); }
void iron_mutex_destroy(iron_mutex_t *m) { pthread_mutex_destroy(MUTEX(m)); }
void iron_cond_init(iron_cond_t *c)      { pthread_cond_init(COND(c), NULL); }
void iron_cond_wait(iron_cond_t *c, iron_mutex_t *m) {
    bool expired;
    if (!sched_cond_wait(COND(c), MUTEX(m), -1, &expired)) pthread_cond_wait(COND(c), MUTEX(m));
}
void iron_cond_signal(iron_cond_t *c)    { sched_cond_signal(COND(c), false); pthread_cond_signal(COND(c)); }
void iron_cond_broadcast(iron_cond_t *c) { sched_cond_signal(COND(c), true); pthread_cond_broadcast(COND(c)); }
void iron_cond_destroy(iron_cond_t *c)   { pthread_cond_destroy(COND(c)); }
/* glibc and macOS report a lock the thread already holds for writing with
 * EDEADLK, for a read as for a write; it used to be ignored, and the
 * program went on as if it held the lock and later unlocked it twice. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline, cold))
#endif
static void rwlock_fail(int rc, const char *how) {
    if (rc == EDEADLK) {
        char kind[64];
        snprintf(kind, sizeof(kind), "RWLock %s", how);
        iron_panic_lock_reentry(kind);
    }
    iron_panic_lock_failed("RWLock", how, rc);
}
static inline void rwlock_check(int rc, const char *how) {
    if (rc != 0) rwlock_fail(rc, how);
}
_Static_assert(sizeof(pthread_rwlock_t) + 3 * sizeof(uint64_t) <= sizeof(((iron_rwlock_t *)0)->opaque),
               "the storage of an RWLock has room for its rank");
void iron_rwlock_init(iron_rwlock_t *l) {
    /* (No rank, see iron_rwlock_set_rank: the storage may be reused.) */
    memset(l->opaque + sizeof(pthread_rwlock_t), 0, sizeof(l->opaque) - sizeof(pthread_rwlock_t));
    rwlock_check(pthread_rwlock_init(RWLOCK(l), NULL), "create");
}
void iron_rwlock_rdlock(iron_rwlock_t *l) {
    int rc;
    if (!sched_rwlock_lock(RWLOCK(l), false, &rc)) rc = pthread_rwlock_rdlock(RWLOCK(l));
    rwlock_check(rc, "read");
}
void iron_rwlock_wrlock(iron_rwlock_t *l) {
    int rc;
    if (!sched_rwlock_lock(RWLOCK(l), true, &rc)) rc = pthread_rwlock_wrlock(RWLOCK(l));
    rwlock_check(rc, "write");
}
bool iron_rwlock_try_wrlock(iron_rwlock_t *l) {
    if (pthread_rwlock_trywrlock(RWLOCK(l)) != 0) return false;
    if (iron_sched_on && t_sched) sched_holds(t_sched, RWLOCK(l), true);
    return true;
}
void iron_rwlock_rdunlock(iron_rwlock_t *l) {
    int rc;
    if (!sched_rwlock_unlock(RWLOCK(l), &rc)) rc = pthread_rwlock_unlock(RWLOCK(l));
    rwlock_check(rc, "read unlock");
}
void iron_rwlock_wrunlock(iron_rwlock_t *l) {
    int rc;
    if (!sched_rwlock_unlock(RWLOCK(l), &rc)) rc = pthread_rwlock_unlock(RWLOCK(l));
    rwlock_check(rc, "write unlock");
}
void iron_rwlock_destroy(iron_rwlock_t *l)  { pthread_rwlock_destroy(RWLOCK(l)); }

#endif

/* A wait with a limit. `Time.sleep` in a task of a TaskGroup and its time
 * limits rest on it, so it does not follow the wall clock where the system
 * has a wait on another one (glibc 2.30, macOS): a clock set back an hour
 * would have made it an hour longer. */
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 30))
#define IRON_COND_CLOCKWAIT 1
#define TIMEDWAIT_CLOCK CLOCK_MONOTONIC
/* (declared only with _GNU_SOURCE) */
int pthread_cond_clockwait(pthread_cond_t *cond, pthread_mutex_t *mutex, clockid_t clock,
                           const struct timespec *until);
#elif !defined(__APPLE__)
#define TIMEDWAIT_CLOCK CLOCK_REALTIME
#endif
#ifdef IRON_TASKS_VIRTUAL
#include "runtime/iron_tasks_impl.h"
#else
int iron_cond_timedwait_ms(iron_cond_t *cv, iron_mutex_t *lock, int timeout_ms) {
    if (timeout_ms < 0) timeout_ms = 0;
    bool expired;
    if (sched_cond_wait(COND(cv), MUTEX(lock), timeout_ms, &expired))
        return expired ? IRON_TIMEDWAIT_EXPIRED : IRON_TIMEDWAIT_OK;
    struct timespec ts;
#if defined(__APPLE__)
    ts.tv_sec  = timeout_ms / 1000;
    ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
    int rc = pthread_cond_timedwait_relative_np(COND(cv), MUTEX(lock), &ts);
#else
    clock_gettime(TIMEDWAIT_CLOCK, &ts);
    ts.tv_sec  += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec  += 1;
        ts.tv_nsec -= 1000000000L;
    }
#ifdef IRON_COND_CLOCKWAIT
    int rc = pthread_cond_clockwait(COND(cv), MUTEX(lock), TIMEDWAIT_CLOCK, &ts);
#else
    int rc = pthread_cond_timedwait(COND(cv), MUTEX(lock), &ts);
#endif
#endif
    if (rc == 0)          return IRON_TIMEDWAIT_OK;
    if (rc == ETIMEDOUT)  return IRON_TIMEDWAIT_EXPIRED;
    return IRON_TIMEDWAIT_ERROR;
}
#endif

#endif

/* ── A foreign library loaded at run time (iron_runtime.h, #1455) ───────── */

/* The OS part is three hooks. A unit test defines IRON_LIBRARY_TEST_LOADER
 * and supplies its own (tests/unit/test_runtime_library.c). Each hook that
 * fails stores the OS error code in *code before anything else runs. */
#if defined(IRON_LIBRARY_TEST_LOADER)
static void *library_os_load(const char *utf8_path, int *status, unsigned long *code);
static void *library_os_symbol(void *module, const char *name, unsigned long *code);
static bool  library_os_unload(void *module, unsigned long *code);
#elif defined(_WIN32)
static void *library_os_load(const char *utf8_path, int *status, unsigned long *code) {
    int units = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8_path, -1, NULL, 0);
    if (units <= 0) {
        *code = GetLastError();
        *status = IRON_LIBRARY_BAD_PATH;
        return NULL;
    }
    wchar_t *wide = (wchar_t *)malloc((size_t)units * sizeof(wchar_t));
    if (!wide) iron_oom_abort("iron_library_open");
    HMODULE module = NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8_path, -1, wide, units) != units) {
        *code = GetLastError();
        *status = IRON_LIBRARY_BAD_PATH;
    } else {
        module = LoadLibraryW(wide);
        if (!module) {
            *code = GetLastError();
            *status = IRON_LIBRARY_NOT_LOADED;
        }
    }
    free(wide);
    return (void *)module;
}
static void *library_os_symbol(void *module, const char *name, unsigned long *code) {
    void *p = (void *)GetProcAddress((HMODULE)module, name);
    if (!p) *code = GetLastError();
    return p;
}
static bool library_os_unload(void *module, unsigned long *code) {
    if (FreeLibrary((HMODULE)module)) return true;
    *code = GetLastError();
    return false;
}
#else
/* No loader here: a program linked with the runtime bundle on Linux is a
 * static executable, where dlopen cannot work, and a dlopen reference in
 * this file would add a libdl dependency to every program on older glibc. */
static void *library_os_load(const char *utf8_path, int *status, unsigned long *code) {
    (void)utf8_path;
    *code = 0;
    *status = IRON_LIBRARY_UNSUPPORTED;
    return NULL;
}
static void *library_os_symbol(void *module, const char *name, unsigned long *code) {
    (void)module; (void)name; *code = 0;
    return NULL;
}
static bool library_os_unload(void *module, unsigned long *code) {
    (void)module; *code = 0;
    return false;
}
#endif

enum { LIBRARY_CLOSED = 0, LIBRARY_OPENING, LIBRARY_OPEN, LIBRARY_CLOSING };

/* The guard is a count of the calls in flight and a state, not a reader
 * lock: a thread that holds a reader lock and takes it again deadlocks
 * once a writer queues between the two, which is what a guarded call
 * that fires a callback making another guarded call would do while a
 * close waits. All atomics are sequentially consistent: enter writes
 * `calls` and then reads `state`, close writes `state` and then reads
 * `calls`, so either the call backs out or the close sees it. */
struct iron_library {
    atomic_int  state;
    atomic_long calls;        /* threads between a counted enter and its exit */
    atomic_int  locks_ready;  /* lock and idle made; never destroyed */
    iron_mutex_t lock;
    iron_cond_t  idle;        /* broadcast when calls reaches 0 during a close */
    void *module;
    const Iron_LibraryExport *exports;
    size_t count;
    char error[240];          /* written only by the thread that won open or close */
};
_Static_assert(sizeof(struct iron_library) <= sizeof(((Iron_Library *)0)->opaque), "Iron_Library storage");
_Static_assert(_Alignof(struct iron_library) <= 16, "Iron_Library alignment");
#define LIBRARY(lib) ((struct iron_library *)(void *)(lib)->opaque)

/* Guarded calls the calling thread is inside, of any library. */
#ifdef IRON_TASKS_VIRTUAL
static IronTaskSlot t_library_calls_slot;
#define t_library_calls (*(unsigned long *)iron_task_slot(&t_library_calls_slot, sizeof(unsigned long)))
#else
static _Thread_local unsigned long t_library_calls;
#endif

/* Shared by leave and by a refused enter: a refused enter raised the count
 * for a moment, and a close may have seen it and be waiting. */
static void library_exit(struct iron_library *l) {
    long left = atomic_fetch_sub(&l->calls, 1) - 1;
    if (left < 0) {
        fflush(stdout);
        fputs("fatal: iron_library_leave without a matching iron_library_enter\n", stderr);
        fflush(stderr);
        abort();
    }
    if (left == 0 && atomic_load(&l->state) == LIBRARY_CLOSING) {
        iron_mutex_lock(&l->lock);
        iron_cond_broadcast(&l->idle);
        iron_mutex_unlock(&l->lock);
    }
}

bool iron_library_enter(Iron_Library *lib) {
    struct iron_library *l = LIBRARY(lib);
    atomic_fetch_add(&l->calls, 1);
    if (atomic_load(&l->state) != LIBRARY_OPEN) {
        library_exit(l);
        return false;
    }
    t_library_calls++;
#ifdef IRON_TASKS_VIRTUAL
    IRON_FOREIGN_ENTER();
#endif
    return true;
}

void iron_library_leave(Iron_Library *lib) {
    struct iron_library *l = LIBRARY(lib);
    if (t_library_calls == 0) {
        fflush(stdout);
        fputs("fatal: iron_library_leave on a thread that is not inside iron_library_enter\n", stderr);
        fflush(stderr);
        abort();
    }
    t_library_calls--;
#ifdef IRON_TASKS_VIRTUAL
    iron_foreign_leave();
#endif
    library_exit(l);
}

bool iron_library_in_call(void) { return t_library_calls != 0; }

const char *iron_library_error(const Iron_Library *lib) {
    return ((const struct iron_library *)(const void *)lib->opaque)->error;
}

static void library_null_slots(const Iron_LibraryExport *exports, size_t count) {
    void *none = NULL;
    for (size_t i = 0; i < count; i++) memcpy(exports[i].slot, &none, sizeof none);
}

/* Appends to error[] at *n, keeping `reserve` bytes and the terminator
 * free; true while it fits. */
static bool library_append(struct iron_library *l, size_t *n, size_t reserve, const char *text) {
    size_t len = strlen(text);
    if (*n + len + reserve >= sizeof l->error) return false;
    memcpy(l->error + *n, text, len + 1);
    *n += len;
    return true;
}
/* The first missing name is always shown, cut short with "..." when it
 * does not fit whole. */
static void library_append_cut(struct iron_library *l, size_t *n, size_t reserve, const char *text) {
    if (library_append(l, n, reserve, text)) return;
    size_t room = sizeof l->error - 1 - reserve - *n;
    if (room <= 3) return;
    memcpy(l->error + *n, text, room - 3);
    memcpy(l->error + *n + room - 3, "...", 4);
    *n += room;
}

int iron_library_open(Iron_Library *lib, const char *utf8_path,
                      const Iron_LibraryExport *exports, size_t count) {
    struct iron_library *l = LIBRARY(lib);
    int expected = LIBRARY_CLOSED;
    if (!atomic_compare_exchange_strong(&l->state, &expected, LIBRARY_OPENING))
        return IRON_LIBRARY_ALREADY_OPEN;   /* the error text belongs to the winner */
    if (!atomic_load(&l->locks_ready)) {
        iron_mutex_init(&l->lock);
        iron_cond_init(&l->idle);
        atomic_store(&l->locks_ready, 1);
    }
    l->error[0] = 0;
    library_null_slots(exports, count);

    int status = IRON_LIBRARY_OK;
    unsigned long code = 0;
    void *module = library_os_load(utf8_path ? utf8_path : "", &status, &code);
    if (!module) {
        if (status == IRON_LIBRARY_BAD_PATH)
            snprintf(l->error, sizeof l->error, "the library path is not valid UTF-8");
        else if (status == IRON_LIBRARY_UNSUPPORTED)
            snprintf(l->error, sizeof l->error,
                     "loading a library at run time is not supported on this platform");
        else {
            status = IRON_LIBRARY_NOT_LOADED;
            /* a long path is cut short in the text only */
            snprintf(l->error, sizeof l->error, "cannot load %.180s (Windows error %lu)",
                     utf8_path ? utf8_path : "", code);
        }
        atomic_store(&l->state, LIBRARY_CLOSED);
        return status;
    }

    /* Every name is looked up before any slot is written: a half-bound
     * table is what this helper exists to prevent. */
    void **found = count ? (void **)calloc(count, sizeof(void *)) : NULL;
    if (count && !found) iron_oom_abort("iron_library_open");
    size_t missing = 0, first_missing = 0;
    unsigned long missing_code = 0;
    for (size_t i = 0; i < count; i++) {
        unsigned long c = 0;
        found[i] = exports[i].name ? library_os_symbol(module, exports[i].name, &c) : NULL;
        if (!found[i]) {
            if (!missing) { first_missing = i; missing_code = c; }
            missing++;
        }
    }
    if (missing) {
        unsigned long unload_code = 0;
        (void)library_os_unload(module, &unload_code);
        char tail[48];
        snprintf(tail, sizeof tail, " (Windows error %lu)", missing_code);
        size_t n = 0, listed = 0;
        library_append(l, &n, 0, missing == 1 ? "the library has no export " : "the library has no exports ");
        /* room for the tail and an " and <k> more" */
        size_t reserve = strlen(tail) + 32;
        for (size_t i = first_missing; i < count; i++) {
            if (found[i]) continue;
            const char *name = exports[i].name ? exports[i].name : "(null)";
            if (!listed) library_append_cut(l, &n, reserve, name);
            else if (!library_append(l, &n, reserve, ", ") || !library_append(l, &n, reserve, name)) break;
            listed++;
        }
        if (listed < missing) {
            if (listed && n >= 2 && l->error[n - 2] == ',' && l->error[n - 1] == ' ') n -= 2;
            l->error[n] = 0;
            char more[32];
            snprintf(more, sizeof more, " and %zu more", missing - listed);
            library_append(l, &n, 0, more);
        }
        library_append(l, &n, 0, tail);
        free(found);
        atomic_store(&l->state, LIBRARY_CLOSED);
        return IRON_LIBRARY_NO_EXPORT;
    }
    for (size_t i = 0; i < count; i++) memcpy(exports[i].slot, &found[i], sizeof(void *));
    free(found);
    l->module = module;
    l->exports = exports;
    l->count = count;
    atomic_store(&l->state, LIBRARY_OPEN);   /* last: after the slots */
    return IRON_LIBRARY_OK;
}

int iron_library_close(Iron_Library *lib) {
    struct iron_library *l = LIBRARY(lib);
    /* Before any state change: a close that waited for this thread's own
     * call would never return. */
    if (t_library_calls) return IRON_LIBRARY_IN_CALL;
    int expected = LIBRARY_OPEN;
    if (!atomic_compare_exchange_strong(&l->state, &expected, LIBRARY_CLOSING))
        return IRON_LIBRARY_NOT_OPEN;
    iron_mutex_lock(&l->lock);
    while (atomic_load(&l->calls) != 0) iron_cond_wait(&l->idle, &l->lock);
    iron_mutex_unlock(&l->lock);
    library_null_slots(l->exports, l->count);
    unsigned long code = 0;
    bool unloaded = library_os_unload(l->module, &code);
    l->module = NULL;
    l->exports = NULL;
    l->count = 0;
    if (unloaded) l->error[0] = 0;
    else snprintf(l->error, sizeof l->error, "the library could not be unloaded (Windows error %lu)", code);
    atomic_store(&l->state, LIBRARY_CLOSED);   /* last: after the unload */
    return unloaded ? IRON_LIBRARY_OK : IRON_LIBRARY_UNLOAD_FAILED;
}

/* ── Environment and command line ───────────────────────────────────────── */

#ifdef _WIN32
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")

/* UTF-8 <-> UTF-16 for the wide Windows APIs; the result is malloc'd. */
static wchar_t *os_utf8_to_wide(const char *s, size_t len) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, (int)len, NULL, 0);
    wchar_t *w = (wchar_t *)malloc(((size_t)n + 1) * sizeof(wchar_t));
    if (!w) iron_oom_abort("OS: text for a system call");
    MultiByteToWideChar(CP_UTF8, 0, s, (int)len, w, n);
    w[n] = 0;
    return w;
}

static char *os_wide_to_utf8(const wchar_t *w, int *out_len) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = (char *)malloc(n > 0 ? (size_t)n : 1);
    if (!s) iron_oom_abort("OS: text from a system call");
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    else s[0] = 0;
    if (out_len) *out_len = n > 0 ? n - 1 : 0;
    return s;
}

/* The command line as UTF-8: the C runtime's argv is in the ANSI code
 * page, so non-ASCII arguments would not round-trip. */
int iron_os_utf8_args(char ***out) {
    int n = 0;
    LPWSTR *w = CommandLineToArgvW(GetCommandLineW(), &n);
    *out = NULL;
    if (!w) return 0;
    char **v = (char **)calloc(n > 0 ? (size_t)n : 1, sizeof(char *));
    if (v) for (int i = 0; i < n; i++) v[i] = os_wide_to_utf8(w[i], NULL);
    LocalFree(w);
    *out = v;
    return v ? n : 0;
}

void iron_os_utf8_args_free(char **v, int n) {
    if (!v) return;
    for (int i = 0; i < n; i++) free(v[i]);
    free(v);
}

/* The variable's value as UTF-8 (malloc'd), or NULL when it is not set.
 * NULL means only that: a copy that cannot be allocated stops the program
 * (#1876), as every other allocation of the runtime does. */
static char *os_getenv(const Iron_String *name, int *out_len) {
    wchar_t *wn = os_utf8_to_wide(iron_string_cstr(name), iron_string_byte_len(name));
    DWORD need = GetEnvironmentVariableW(wn, NULL, 0);
    if (need == 0) {
        bool unset = GetLastError() == ERROR_ENVVAR_NOT_FOUND;
        free(wn);
        if (unset) return NULL;
        char *empty = (char *)malloc(1);
        if (!empty) iron_oom_abort("OS: environment variable");
        empty[0] = 0;
        if (out_len) *out_len = 0;
        return empty;
    }
    wchar_t *wv = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (!wv) iron_oom_abort("OS: environment variable");
    wv[0] = 0;  /* the value read as empty if the variable went away meanwhile */
    GetEnvironmentVariableW(wn, wv, need);
    free(wn);
    char *v = os_wide_to_utf8(wv, out_len);
    free(wv);
    return v;
}
#else
static char *os_getenv(const Iron_String *name, int *out_len) {
    const char *v = getenv(iron_string_cstr(name));
    if (!v) return NULL;
    size_t n = strlen(v);
    char *copy = (char *)malloc(n + 1);
    if (!copy) iron_oom_abort("OS: environment variable");
    memcpy(copy, v, n + 1);
    if (out_len) *out_len = (int)n;
    return copy;
}
#endif

/* os.iron: OS.has_env(name) and OS.env_or(name, fallback); OS.env(name)
 * is written in Iron on top of them. */
/* A name that is empty or holds '=' or a zero byte names no variable
 * (getenv would look up a prefix of it, or a different variable). */
static bool os_env_name_ok(const Iron_String *name) {
    size_t n = iron_string_byte_len(name);
    const char *p = iron_string_cstr(name);
    return n > 0 && memchr(p, '\0', n) == NULL && memchr(p, '=', n) == NULL;
}

bool Iron_os_has_env(Iron_String name) {
    if (!os_env_name_ok(&name)) return false;
    char *v = os_getenv(&name, NULL);
    bool set = v != NULL;
    free(v);
    return set;
}

Iron_String Iron_os_env_or(Iron_String name, Iron_String fallback) {
    int len = 0;
    char *v = os_env_name_ok(&name) ? os_getenv(&name, &len) : NULL;
    if (!v) return iron_string_from_cstr(iron_string_cstr(&fallback),
                                         iron_string_byte_len(&fallback));
    Iron_String s = iron_string_from_cstr(v, (size_t)len);
    free(v);
    return s;
}

/* Over-aligned blocks for list storage of `//iron:align=N` objects
 * (iron_intrinsics.h). Freed only with iron_mem_free_aligned: on the
 * Windows UCRT _aligned_malloc blocks need _aligned_free. */
void *iron_mem_alloc_aligned(size_t size, size_t align) {
    if (align < sizeof(void *)) align = sizeof(void *);
    iron_alloc_enter(IRON_ALLOC_HEAP, size, false, "aligned block");
    if (size == 0) size = align;
#ifdef _WIN32
    void *p = _aligned_malloc(size, align);
#else
    void *p = NULL;
    if (posix_memalign(&p, align, size) != 0) p = NULL;
#endif
    iron_alloc_leave();
    return p;
}

void iron_mem_free_aligned(void *p) {
#ifdef _WIN32
    /* (Its block is not one of malloc: only a view that starts with it is
     * found.) */
    if (p && iron_view_is_pinned(p)) iron_view_pinned_panic();
    _aligned_free(p);
#else
    IRON_VIEW_FREE_CHECK(p);
    IRON_LENT_BLOCK_GONE(p);
    free(p);
#endif
}

void *iron_mem_realloc_aligned(void *p, size_t old_size, size_t new_size, size_t align) {
    iron_alloc_enter(IRON_ALLOC_HEAP, new_size, p != NULL, "aligned block");
    void *n = iron_mem_alloc_aligned(new_size, align);
    iron_alloc_leave();
    if (!n) return NULL;
    if (p) {
        memcpy(n, p, old_size < new_size ? old_size : new_size);
        iron_mem_free_aligned(p);
    }
    return n;
}

/* os.iron: OS.trap_shutdown_signals() and OS.shutdown_signal().
 *
 * After the trap is installed, SIGINT and SIGTERM (Ctrl+C, Ctrl+Break and
 * console close on Windows) no longer end the process: the handler records
 * the first signal and the program polls OS.shutdown_signal() to drain and
 * exit on its own. A second signal of either kind ends the process at once,
 * so a stuck shutdown can still be interrupted.
 *
 * The signal also ends a Time.sleep of the main thread (manual 9.6), on
 * every system (#2224). The main thread is the one that ran
 * iron_runtime_init, which notes itself with iron_os_note_main_thread().
 *   POSIX: the system may give a signal sent to the process to any thread
 *     that does not block it. The thread that got it records it, and when
 *     that is not the main thread it sends the signal on to the main
 *     thread, where the handler runs once more only to end the sleep
 *     (EINTR) and counts nothing.
 *   Windows: a console control handler runs in a thread of its own and
 *     interrupts nothing, so the handler sets an event and the sleep of
 *     the main thread waits on that event with the time as its limit
 *     (iron_os_sleep_ns).
 *
 * A signal that arrived while the main thread was awake, and that the
 * program has not read yet, ends its next sleep as that sleep begins
 * (#2531): a loop that polls and then sleeps does not sleep through a
 * signal that came between the two. One sleep at most: the sleep that a
 * signal ended has noticed it, as OS.shutdown_signal() has. */
/* Written by a handler in any thread and read by any thread: only through
 * the atomic builtins, which are safe in a signal handler. */
static int os_shutdown_signo = 0;
#define OS_SIGNO_LOAD()   __atomic_load_n(&os_shutdown_signo, __ATOMIC_SEQ_CST)
#define OS_SIGNO_STORE(v) __atomic_store_n(&os_shutdown_signo, (v), __ATOMIC_SEQ_CST)
/* The recorded signal was read, or has ended a sleep of the main thread. */
static int os_signal_noticed = 0;
static void os_notice_signal(void) {
    if (OS_SIGNO_LOAD() != 0) __atomic_store_n(&os_signal_noticed, 1, __ATOMIC_SEQ_CST);
}
/* Whether a signal is recorded that nothing has noticed; it is now. */
static bool os_take_unnoticed_signal(void) {
    return OS_SIGNO_LOAD() != 0 && __atomic_exchange_n(&os_signal_noticed, 1, __ATOMIC_SEQ_CST) == 0;
}

#ifdef _WIN32
static volatile LONG os_main_thread_id = 0;
/* Auto-reset, created once by the first OS.trap_shutdown_signals() and
 * kept for the life of the process. Only the main thread waits on it. */
static volatile PVOID os_wake_event = NULL;
/* Held by the handler while it records the signal and sets the event, and
 * by the sleep while it clears the event. Without it a main thread that
 * was awake could read the record, begin a sleep and clear the event
 * before the handler had set it, and that sleep would be cut. */
static SRWLOCK os_wake_lock = SRWLOCK_INIT;

void iron_os_note_main_thread(void) {
    InterlockedExchange(&os_main_thread_id, (LONG)GetCurrentThreadId());
}

static BOOL WINAPI os_console_handler(DWORD kind) {
    switch (kind) {
    case CTRL_C_EVENT: case CTRL_BREAK_EVENT: case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT: {
        AcquireSRWLockExclusive(&os_wake_lock);
        if (OS_SIGNO_LOAD() != 0) {
            ReleaseSRWLockExclusive(&os_wake_lock);
            ExitProcess(130);
        }
        OS_SIGNO_STORE(kind == CTRL_C_EVENT ? 2 : 15);
        HANDLE ev = (HANDLE)InterlockedCompareExchangePointer(&os_wake_event, NULL, NULL);
        if (ev) SetEvent(ev);
        ReleaseSRWLockExclusive(&os_wake_lock);
        if (kind == CTRL_C_EVENT || kind == CTRL_BREAK_EVENT) return TRUE;
        /* Console close and system shutdown: Windows ends the process as
         * soon as this handler returns, whatever it returns, and otherwise
         * when its own limit runs out (about five seconds for a close).
         * The program drains and exits within that time only if the
         * handler does not return, so it waits here; the exit of the
         * program ends this thread. */
        Sleep(INFINITE);
        return TRUE;
    }
    default:
        return FALSE;
    }
}

/* Time.sleep and Time.sleep_ns on Windows, ns > 0. A sleep of the main thread ends when the
 * console handler records a signal during it; every other sleep is whole.
 * A signal that was recorded while the main thread was awake ends the
 * sleep at its beginning when nothing has noticed it yet, and otherwise
 * cuts no later sleep: the event is cleared when the sleep begins. The
 * lock makes that exact, a signal is before the sleep or in it.
 *
 * The sleep waits on a high-resolution timer (Windows 10 1803 and later).
 * Sleep and a wait with a limit count in ticks of the system timer, 15.6 ms
 * unless some program asked for less, so Time.sleep(1) took 16 ms on
 * average where it takes 1.1 ms on Linux and under Wine (#2618). Where
 * the system has no such timer the sleep is Sleep or the wait on the
 * event, as before, whose unsigned 32-bit count ends in a value that
 * means "for ever", so a long sleep goes in steps.
 *
 * Under Wine the sleep stays Sleep: Wine's Sleep is exact to the
 * millisecond and needs nothing but the program's own thread, while a
 * timer is served by Wine's server process, and a sleep of 50 ms came back
 * 10 ms late on average while that server was starting its services. */
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
/* 1 on Windows itself, 2 under Wine, whose ntdll alone exports
 * wine_get_version; 0 until the first sleep asks. */
static volatile LONG os_sleep_route;
static bool os_sleep_by_timer(void) {
    LONG route = os_sleep_route;
    if (route == 0) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        route = ntdll && GetProcAddress(ntdll, "wine_get_version") ? 2 : 1;
        os_sleep_route = route;
    }
    return route == 1;
}
void iron_os_sleep_ns(int64_t ns) {
    HANDLE ev = (HANDLE)InterlockedCompareExchangePointer(&os_wake_event, NULL, NULL);
    if ((LONG)GetCurrentThreadId() != os_main_thread_id) {
        ev = NULL;
    } else {
        AcquireSRWLockExclusive(&os_wake_lock);
        bool unnoticed = os_take_unnoticed_signal();
        if (ev) ResetEvent(ev);
        ReleaseSRWLockExclusive(&os_wake_lock);
        if (unnoticed) return;
    }
    /* A timer of this sleep alone: nothing is kept for the thread, so a
     * thread the program did not start leaves nothing behind. */
    HANDLE timer = os_sleep_by_timer()
        ? CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)
        : NULL;
    /* A wait may come back before its time (a wait with a limit up to one
     * tick of the system timer), and a sleep is never shorter than its
     * time: the monotonic clock of Time.now_ms decides when it is over.
     * Times are in units of 100 ns, the unit of the timer; the longest
     * step is the 0x7fffffff ms of the wait with a limit. */
    const uint64_t unit = 10000u;                      /* 100 ns in a ms */
    const uint64_t longest = (uint64_t)0x7fffffffu * unit;
    uint64_t whole = ((uint64_t)ns + 99u) / 100u;
    LARGE_INTEGER freq, start, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    for (;;) {
        QueryPerformanceCounter(&now);
        uint64_t ticks = (uint64_t)(now.QuadPart - start.QuadPart);
        uint64_t f = (uint64_t)freq.QuadPart;
        uint64_t elapsed = ticks / f * (1000u * unit) + ticks % f * (1000u * unit) / f;
        if (elapsed >= whole) break;
        uint64_t left = whole - elapsed;
        if (left > longest) left = longest;
        if (timer) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)left;            /* negative: from now */
            HANDLE both[2] = { timer, ev };
            if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
                DWORD woke = WaitForMultipleObjects(ev ? 2 : 1, both, FALSE, INFINITE);
                if (woke == WAIT_OBJECT_0) continue;       /* the timer */
                if (woke == WAIT_OBJECT_0 + 1) {           /* a signal */
                    os_notice_signal();
                    break;
                }
            }
            /* The timer cannot be set or waited on: sleep the old way. */
            CloseHandle(timer);
            timer = NULL;
            continue;
        }
        DWORD step = (DWORD)((left + unit - 1) / unit);
        if (!ev) {
            Sleep(step);
        } else if (WaitForSingleObject(ev, step) != WAIT_TIMEOUT) {
            /* WAIT_OBJECT_0: a signal. WAIT_FAILED cannot happen with a
             * handle that is never closed; it must not become a loop that
             * does not sleep, so it ends the sleep too. */
            os_notice_signal();
            break;
        }
    }
    if (timer) CloseHandle(timer);
}

void Iron_os_trap_shutdown_signals(void) {
    if (InterlockedCompareExchangePointer(&os_wake_event, NULL, NULL) == NULL) {
        HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
        /* Without the event the trap still works and a sleep is whole, as
         * before #2224. Two threads that trap at once: one event stays. */
        if (ev && InterlockedCompareExchangePointer(&os_wake_event, ev, NULL) != NULL) CloseHandle(ev);
    }
    if (!SetConsoleCtrlHandler(os_console_handler, TRUE)) {
        DWORD code = GetLastError();
        char msg[256];
        DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                 NULL, code, 0, msg, (DWORD)sizeof(msg), NULL);
        while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r' || msg[n - 1] == ' ')) n--;
        msg[n] = 0;
        iron_panic_trap_signal("the console control events", (long)code, n > 0 ? msg : "unknown error");
    }
}
#else
static pthread_t os_main_thread;
static volatile sig_atomic_t os_main_thread_known = 0;

void iron_os_note_main_thread(void) {
    os_main_thread = pthread_self();
    os_main_thread_known = 1;
}

static bool os_on_main_thread(void) {
#ifdef __EMSCRIPTEN__
    return true;
#else
    return !os_main_thread_known || pthread_equal(pthread_self(), os_main_thread);
#endif
}

/* Time.sleep and Time.sleep_ns, ns > 0. The result of nanosleep is ignored
 * but for the signal: with a positive time its only failure is EINTR. A
 * signal that arrives between the check and the system call is not seen
 * by this sleep: a few instructions, which only a sleep that swaps the
 * signal mask would close. */
void iron_os_sleep_ns(int64_t ns) {
    bool on_main = os_on_main_thread();
    if (on_main && os_take_unnoticed_signal()) return;
    struct timespec ts;
    ts.tv_sec  = (time_t)(ns / 1000000000);
    ts.tv_nsec = (long)(ns % 1000000000);
    if (nanosleep(&ts, NULL) != 0 && on_main) os_notice_signal();
}

/* Set by a thread that sent the signal on to the main thread, cleared by
 * the main thread's handler when that copy arrives. */
static int os_wake_forwarded = 0;

static void os_shutdown_handler(int signo) {
    int saved_errno = errno;
    bool on_main = os_on_main_thread();
#ifndef __EMSCRIPTEN__
    /* The copy another thread sent on: it has done its work by running
     * here, and is not a second signal. */
    if (on_main && __atomic_exchange_n(&os_wake_forwarded, 0, __ATOMIC_SEQ_CST) != 0) {
        errno = saved_errno;
        return;
    }
#endif
    if (OS_SIGNO_LOAD() != 0) {
        signal(signo, SIG_DFL);
        raise(signo);
        return;
    }
    /* Recorded by the thread that got the signal, so that it counts even
     * when the main thread blocks it, and a second one ends the process
     * whichever thread gets it. */
    OS_SIGNO_STORE(signo);
#ifndef __EMSCRIPTEN__
    if (!on_main) {
        /* pthread_kill is async-signal-safe. If the system refuses, the
         * main thread sleeps on, as before #2224. */
        __atomic_store_n(&os_wake_forwarded, 1, __ATOMIC_SEQ_CST);
        if (pthread_kill(os_main_thread, signo) != 0) {
            __atomic_store_n(&os_wake_forwarded, 0, __ATOMIC_SEQ_CST);
        }
    }
#endif
    errno = saved_errno;
}

/* Install the shutdown handler for one signal. A program that asked for
 * the trap and did not get it would be killed in the middle of its work by
 * the signal it believes it handles, so a refusal stops it here with the
 * system's error (#1876). Not static: the unit test asks for a signal the
 * system refuses. */
void iron_os_trap_signal(int signo, const char *name) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = os_shutdown_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    if (sigaction(signo, &sa, NULL) != 0) {
        int err = errno;
        iron_panic_trap_signal(name, (long)err, strerror(err));
    }
}

void Iron_os_trap_shutdown_signals(void) {
    iron_os_trap_signal(SIGINT, "SIGINT");
    iron_os_trap_signal(SIGTERM, "SIGTERM");
}
#endif

/* The first signal, or 0 for none; os.iron turns the 0 into null. */
int64_t Iron_os__shutdown_signal(void) {
    int signo = OS_SIGNO_LOAD();
    if (signo != 0) os_notice_signal();
    return (int64_t)signo;
}

int64_t Iron_os_pid(void) {
#ifdef _WIN32
    return (int64_t)GetCurrentProcessId();
#else
    return (int64_t)getpid();
#endif
}

/* os.iron: OS.exit(code). Flushes standard output and error and ends the
 * process with the status. Drops, defers and other tasks do not run: it is
 * for fatal errors and command-line tools. A status outside 0..255 is a
 * panic: POSIX keeps the low 8 bits, so exit(256) would end the program
 * with 0, which its caller reads as success (#1876). The site comes from
 * the macro of iron_runtime.h. */
void (Iron_os_exit)(int64_t code, const char *site_file, int site_line) {
    if (code < 0 || code > 255) iron_panic_exit_code(site_file, site_line, code);
    fflush(stdout);
    fflush(stderr);
    exit((int)code);
}

/* os.iron: OS.cpu_count(). The CPUs this process may run on: the affinity
 * mask on Linux (so a container or taskset limit is respected), the online
 * processors elsewhere. At least 1. */
int64_t Iron_os_cpu_count(void) {
#ifdef _WIN32
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return n > 0 ? (int64_t)n : 1;
#else
  #ifdef __linux__
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        int n = CPU_COUNT(&set);
        if (n > 0) return n;
    }
  #endif
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int64_t)n : 1;
#endif
}
