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
void  *iron_mem_alloc(size_t size)                        { return malloc(size ? size : 1); }
void  *iron_mem_calloc(size_t count, size_t size)         { return calloc(count ? count : 1, size ? size : 1); }
/* A list buffer an element pointer is borrowed from (iron_list_pin) must
 * not move or go away while the borrowing call runs (#543). */
void  *iron_mem_realloc(void *ptr, size_t size) {
    IRON_LIST_PIN_CHECK(ptr);
    return realloc(ptr, size ? size : 1);
}
void   iron_mem_free(void *ptr) {
    IRON_LIST_PIN_CHECK(ptr);
    free(ptr);
}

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
void iron_exit(int code)                         { exit(code); }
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
static _Thread_local struct { int64_t code; int64_t sys; int64_t count; } iron_io_last;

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
 * Opens the file for reading and writing, creating it when it does not
 * exist; an existing file keeps its contents (it used to be opened with
 * fopen "w", which truncated it, and the FILE was never freed). A path
 * that is empty or holds a zero byte opens nothing (-1). On failure the
 * reason is this thread's last file error. */
int iron_filehandle_open(const char *path, size_t len) {
    if (!path || len == 0 || memchr(path, '\0', len) != NULL) {
        iron_io_error_set(IRON_ERR_IO_INVALID_ARGUMENT, 0, 0);
        return -1;
    }
#ifdef _WIN32
    int fd = _open(path, _O_RDWR | _O_CREAT | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
#endif
    if (fd < 0) {
        int saved = errno;
        int64_t code = iron_io_error_kind_at(path, &saved, true);
        iron_io_error_set(code, saved, 0);
    }
    if (fd >= 0) iron_filehandle_register(fd);
    return fd;
}

/* Which FileHandle owns an open descriptor. A FileHandle value is a small
 * record that generated code copies freely (a match subject, a loop
 * variable, a payload binding), so `close()` may run on a copy while the
 * owner still holds the descriptor number, and the owner's drop then
 * closes that number again. By then the number may belong to another file
 * or socket of the program. So every open gets a stamp, the handle
 * carries it, and a close does something only while the descriptor is
 * still registered under that stamp: the first close of a handle closes
 * the file, every later one (through any copy) does nothing. */
static atomic_flag g_fh_lock = ATOMIC_FLAG_INIT;
static int64_t    *g_fh_stamps;      /* by descriptor; 0: not a FileHandle's */
static size_t      g_fh_cap;
static int64_t     g_fh_next;

static void fh_lock(void) {
    while (atomic_flag_test_and_set_explicit(&g_fh_lock, memory_order_acquire)) {
#ifdef _WIN32
        Sleep(0);
#else
        sched_yield();
#endif
    }
}
static void fh_unlock(void) {
    atomic_flag_clear_explicit(&g_fh_lock, memory_order_release);
}

void iron_filehandle_register(int fd) {
    if (fd < 0) return;
    fh_lock();
    if ((size_t)fd >= g_fh_cap) {
        size_t cap = g_fh_cap ? g_fh_cap : 64;
        while (cap <= (size_t)fd) cap *= 2;
        int64_t *grown = (int64_t *)realloc(g_fh_stamps, cap * sizeof(int64_t));
        if (!grown) {
            fh_unlock();
            iron_oom_abort("iron_os.c:iron_filehandle_register");
        }
        memset(grown + g_fh_cap, 0, (cap - g_fh_cap) * sizeof(int64_t));
        g_fh_stamps = grown;
        g_fh_cap = cap;
    }
    g_fh_stamps[fd] = ++g_fh_next;
    fh_unlock();
}

int64_t iron_filehandle_stamp(int fd) {
    int64_t stamp = 0;
    if (fd < 0) return 0;
    fh_lock();
    if ((size_t)fd < g_fh_cap) stamp = g_fh_stamps[fd];
    fh_unlock();
    return stamp;
}

int64_t Iron_filehandle__open_fd(Iron_String path) {
    return iron_filehandle_open(iron_string_cstr(&path), iron_string_byte_len(&path));
}

void iron_filehandle_close(int fd, int64_t stamp) {
    if (fd < 0 || stamp == 0) return;
    bool owned = false;
    fh_lock();
    if ((size_t)fd < g_fh_cap && g_fh_stamps[fd] == stamp) {
        g_fh_stamps[fd] = 0;
        owned = true;
    }
    fh_unlock();
    if (!owned) return;
#ifdef _WIN32
    _close(fd);
#else
    close(fd);
#endif
}

/* ── Threads and locks ──────────────────────────────────────────────────── */

void iron_once(iron_once_t *once, void (*fn)(void)) {
    int expected = 0;
    if (atomic_compare_exchange_strong(&once->state, &expected, 1)) {
        fn();
        IRON_HB_BEFORE(&once->state);
        atomic_store_explicit(&once->state, 2, memory_order_release);
        return;
    }
    while (atomic_load_explicit(&once->state, memory_order_acquire) != 2) {
#ifdef _WIN32
        Sleep(0);
#else
        sched_yield();
#endif
    }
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

#ifdef _WIN32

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
    /* SetThreadDescription is Windows 10 1607 and later: looked up, so
     * older systems still run the program. */
    typedef HRESULT (WINAPI *set_desc_fn)(HANDLE, PCWSTR);
    HMODULE k = GetModuleHandleW(L"kernel32.dll");
    set_desc_fn set_desc = k ? (set_desc_fn)(void (*)(void))GetProcAddress(k, "SetThreadDescription")
                             : NULL;
    if (!set_desc || !name) return;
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
void iron_mutex_unlock(iron_mutex_t *m)  { LeaveCriticalSection(MUTEX(m)); }
void iron_mutex_destroy(iron_mutex_t *m) { DeleteCriticalSection(MUTEX(m)); }
void iron_cond_init(iron_cond_t *c)      { InitializeConditionVariable(COND(c)); }
void iron_cond_wait(iron_cond_t *c, iron_mutex_t *m) { SleepConditionVariableCS(COND(c), MUTEX(m), INFINITE); }
void iron_cond_signal(iron_cond_t *c)    { WakeConditionVariable(COND(c)); }
void iron_cond_broadcast(iron_cond_t *c) { WakeAllConditionVariable(COND(c)); }
void iron_cond_destroy(iron_cond_t *c)   { (void)c; }
void iron_rwlock_init(iron_rwlock_t *l) {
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

/* Asked on every Mutex lock (the holder check), so each thread asks the
 * system once: on Linux it is a system call. A thread's id does not change
 * while it runs, and the runtime does not fork. */
uint64_t iron_thread_os_id(void) {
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

void iron_thread_set_name(const char *name) {
    if (!name) return;
#if defined(__APPLE__)
    pthread_setname_np(name);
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
static _Thread_local bool t_adopted;
static void adopt_exit(void *v) {
    (void)v;
    iron_stack_thread_exit();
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

typedef struct { void *(*fn)(void *); void *arg; } iron_thread_start;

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
    free(start);
#ifdef __linux__
    /* A deep request occasionally made Linux back an 8 MB worker stack with
     * a 2 MB transparent huge page. The resulting RSS steps looked like a
     * leak and multiplied with the worker count. Stacks grow a page at a
     * time and gain nothing from THP, so keep their physical footprint
     * proportional to the pages actually touched. */
    iron_thread_disable_stack_huge_pages();
#endif
    /* Every runtime thread ends here, which gives back its stack scope
     * table number and its cached generation slots. */
    void *r = fn(arg);
    iron_stack_thread_exit();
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
    rc = pthread_create(&th, &attr, iron_thread_proc, start);
    pthread_attr_destroy(&attr);
    if (rc != 0) { free(start); return rc; }
    memcpy(&t->handle, &th, sizeof(th));
    return 0;
}
static pthread_t iron_thread_native(iron_thread_t t) {
    pthread_t th;
    memcpy(&th, &t.handle, sizeof(th));
    return th;
}
int iron_thread_join(iron_thread_t t)   { return pthread_join(iron_thread_native(t), NULL); }
int iron_thread_detach(iron_thread_t t) { return pthread_detach(iron_thread_native(t)); }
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

void iron_mutex_init(iron_mutex_t *m)    { pthread_mutex_init(MUTEX(m), NULL); }
void iron_mutex_lock(iron_mutex_t *m)    { pthread_mutex_lock(MUTEX(m)); }
void iron_mutex_unlock(iron_mutex_t *m)  { pthread_mutex_unlock(MUTEX(m)); }
void iron_mutex_destroy(iron_mutex_t *m) { pthread_mutex_destroy(MUTEX(m)); }
void iron_cond_init(iron_cond_t *c)      { pthread_cond_init(COND(c), NULL); }
void iron_cond_wait(iron_cond_t *c, iron_mutex_t *m) { pthread_cond_wait(COND(c), MUTEX(m)); }
void iron_cond_signal(iron_cond_t *c)    { pthread_cond_signal(COND(c)); }
void iron_cond_broadcast(iron_cond_t *c) { pthread_cond_broadcast(COND(c)); }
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
void iron_rwlock_init(iron_rwlock_t *l)     { rwlock_check(pthread_rwlock_init(RWLOCK(l), NULL), "create"); }
void iron_rwlock_rdlock(iron_rwlock_t *l)   { rwlock_check(pthread_rwlock_rdlock(RWLOCK(l)), "read"); }
void iron_rwlock_wrlock(iron_rwlock_t *l)   { rwlock_check(pthread_rwlock_wrlock(RWLOCK(l)), "write"); }
void iron_rwlock_rdunlock(iron_rwlock_t *l) { rwlock_check(pthread_rwlock_unlock(RWLOCK(l)), "read unlock"); }
void iron_rwlock_wrunlock(iron_rwlock_t *l) { rwlock_check(pthread_rwlock_unlock(RWLOCK(l)), "write unlock"); }
void iron_rwlock_destroy(iron_rwlock_t *l)  { pthread_rwlock_destroy(RWLOCK(l)); }

/* Bounded wait on CLOCK_REALTIME (may jump during an NTP slew; accepted). */
int iron_cond_timedwait_ms(iron_cond_t *cv, iron_mutex_t *lock, int timeout_ms) {
    if (timeout_ms < 0) timeout_ms = 0;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec  += 1;
        ts.tv_nsec -= 1000000000L;
    }
    int rc = pthread_cond_timedwait(COND(cv), MUTEX(lock), &ts);
    if (rc == 0)          return IRON_TIMEDWAIT_OK;
    if (rc == ETIMEDOUT)  return IRON_TIMEDWAIT_EXPIRED;
    return IRON_TIMEDWAIT_ERROR;
}

#endif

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
    if (size == 0) size = align;
#ifdef _WIN32
    return _aligned_malloc(size, align);
#else
    void *p = NULL;
    return posix_memalign(&p, align, size) == 0 ? p : NULL;
#endif
}

void iron_mem_free_aligned(void *p) {
#ifdef _WIN32
    _aligned_free(p);
#else
    free(p);
#endif
}

void *iron_mem_realloc_aligned(void *p, size_t old_size, size_t new_size, size_t align) {
    void *n = iron_mem_alloc_aligned(new_size, align);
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
 * so a stuck shutdown can still be interrupted. */
static volatile sig_atomic_t os_shutdown_signo = 0;

#ifdef _WIN32
static BOOL WINAPI os_console_handler(DWORD kind) {
    switch (kind) {
    case CTRL_C_EVENT: case CTRL_BREAK_EVENT: case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        if (os_shutdown_signo != 0) ExitProcess(130);
        os_shutdown_signo = kind == CTRL_C_EVENT ? 2 : 15;
        return TRUE;
    default:
        return FALSE;
    }
}

void Iron_os_trap_shutdown_signals(void) {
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
static void os_shutdown_handler(int signo) {
    if (os_shutdown_signo != 0) {
        signal(signo, SIG_DFL);
        raise(signo);
        return;
    }
    os_shutdown_signo = signo;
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
int64_t Iron_os__shutdown_signal(void) { return (int64_t)os_shutdown_signo; }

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
