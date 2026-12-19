/* adapter.c: the only code that knows both the library's ABI (standin.h)
 * and Iron's (runtime/iron_runtime.h). It loads the DLL at run time and
 * binds its exports with the runtime's helper (iron_library_open), guards
 * every call into it (iron_library_enter and _leave), turns each callback
 * into one call of an Iron function value and converts text between UTF-16
 * and UTF-8 with the runtime's iron_string_from_utf16 and
 * iron_utf16_from_utf8, which fail on invalid text instead of replacing it
 * and need no import.
 *
 * It needs no Windows SDK: the Win32 functions it calls are declared here
 * and imported through the runtime bundle's kernel32 import library, except
 * NtQuerySystemInformation, which comes from ntapi.def. Build:
 *   clang --target=x86_64-pc-windows-msvc -std=gnu17 -O2 -nostdinc \
 *         -isystem "$(clang -print-resource-dir)/include" -I <iron>/lib \
 *         -c adapter.c -o adapter.obj
 *   llvm-ar rcs adapter.lib adapter.obj
 *   llvm-dlltool -m i386:x86-64 -d ntapi.def -l sbntapi.lib      (the handle count only) */
#include "standin.h"
#include "runtime/iron_runtime.h"
/* Written by `iron check --extern-header=broker_extern.h` from the client
 * package (run.py does it before compiling this file): the prototype of
 * every function the binding declares with `extern func`, and assertions
 * that SbOrderState has the layout of the Iron object of that name. A
 * definition below, or the record in standin.h, that differs from the
 * binding does not compile. */
#include "broker_extern.h"

typedef void *HANDLE;
#define WINAPI __stdcall
__declspec(dllimport) int WINAPI QueryPerformanceCounter(int64_t *ticks);
__declspec(dllimport) int WINAPI QueryPerformanceFrequency(int64_t *ticks);
__declspec(dllimport) HANDLE WINAPI GetCurrentProcess(void);
__declspec(dllimport) int WINAPI GetProcessHandleCount(HANDLE process, uint32_t *count);
__declspec(dllimport) uint32_t WINAPI GetCurrentProcessId(void);
__declspec(dllimport) int32_t WINAPI NtQuerySystemInformation(int32_t cls, void *out, uint32_t size, uint32_t *needed);
void *malloc(size_t size);
void free(void *p);
typedef struct {
    uint32_t cb, PageFaultCount;
    size_t PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage,
           QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage,
           PrivateUsage;
} ProcessMemory;
__declspec(dllimport) int WINAPI K32GetProcessMemoryInfo(HANDLE process, ProcessMemory *out, uint32_t size);

enum { OPEN_OK = 0, OPEN_NO_LIBRARY = 1, OPEN_NO_EXPORT = 2, OPEN_REFUSED = 3, OPEN_TWICE = 4,
       OPEN_BAD_PATH = 5, OPEN_IN_CALLBACK = 6 };

/* The Iron handler: threadsafe func(Int, Int, Int, Int, Int, Float, String, Int) -> Void
 * (kind, thread, sequence, a, b, price, text, tick). An Iron function value
 * is a code pointer that takes its environment first; the generated header
 * spells that C type from the binding's declaration of sbOpen. */
typedef IronExtern_sbOpen_handler Handler;

/* Every call into the library is bracketed by call_begin and call_end. A
 * call made by another thread after, or while, the library closes is
 * answered SB_ERR_STATE instead of jumping into unmapped code, and sbClose
 * unloads only once no call is in flight. */
static Iron_Library g_library;
static int call_begin(void) { return iron_library_enter(&g_library); }
static void call_end(void) { iron_library_leave(&g_library); }
/* sbOpen and sbClose run one at a time: the handler, g_active and the
 * library's own initialise and finalise calls belong together. Callbacks
 * never take this lock (they are refused first), so holding it across
 * SbFinalize, which waits for callbacks, cannot deadlock. */
static iron_once_t g_lifecycle_once = IRON_ONCE_INIT;
static iron_mutex_t g_lifecycle;
static void lifecycle_init(void) { iron_mutex_init(&g_lifecycle); }
static void lifecycle_lock(void) {
    iron_once(&g_lifecycle_once, lifecycle_init);
    iron_mutex_lock(&g_lifecycle);
}
static void lifecycle_unlock(void) { iron_mutex_unlock(&g_lifecycle); }
/* Set while this thread runs the Iron handler inside a callback. */
static _Thread_local int t_in_callback;
static SbInitializeFn g_initialize;
static SbSubscribeFn g_subscribe;
static SbSetLabelFn g_set_label;
static SbGetLabelFn g_get_label;
static SbSnapshotFn g_snapshot;
static SbSendOrderFn g_send_order;
static SbCancelOrderFn g_cancel_order;
static SbGetStatsFn g_get_stats;
static SbFinalizeFn g_finalize;
/* Bound all at once: a missing name leaves every slot null and nothing loaded. */
static const Iron_LibraryExport g_exports[] = {
    IRON_LIBRARY_EXPORT("SbInitialize", g_initialize),
    IRON_LIBRARY_EXPORT("SbSubscribe", g_subscribe),
    IRON_LIBRARY_EXPORT("SbSetLabel", g_set_label),
    IRON_LIBRARY_EXPORT("SbGetLabel", g_get_label),
    IRON_LIBRARY_EXPORT("SbSnapshot", g_snapshot),
    IRON_LIBRARY_EXPORT("SbSendOrder", g_send_order),
    IRON_LIBRARY_EXPORT("SbCancelOrder", g_cancel_order),
    IRON_LIBRARY_EXPORT("SbGetStats", g_get_stats),
    IRON_LIBRARY_EXPORT("SbFinalize", g_finalize),
};
static Iron_Closure g_handler;
static SbStats g_stats;
static char g_error[200];
/* Read by the library's threads, written by the thread that opens and closes. */
static volatile int g_active;
static volatile int64_t g_delivered, g_stray, g_adopt_failed, g_convert_failed;
static int64_t g_frequency;
static int64_t g_order_thread;       /* the thread number order callbacks carry */

static int64_t ticks(void) {
    int64_t t = 0;
    QueryPerformanceCounter(&t);
    return t;
}

static void set_error(const char *text) {
    size_t n = 0;
    for (const char *p = text; *p && n < sizeof g_error - 1; p++) g_error[n++] = *p;
    g_error[n] = 0;
}

/* Every callback comes through here, on a thread the library owns (or, for
 * the last status, on the thread inside sbClose). `text` is UTF-16 that
 * belongs to the library: it is converted to an owned Iron string before
 * the handler runs, and nothing of the library's is kept afterwards. Text
 * that is not valid UTF-16 (an unpaired surrogate) is counted and
 * delivered as the empty string. */
static void deliver(int64_t kind, int64_t thread, int64_t sequence, int64_t a, int64_t b,
                    double price, const SbWide *text, int units, int64_t tick) {
    if (!g_active) {
        /* Before sbOpen published the handler or after sbClose withdrew it:
         * the handler may be gone, so Iron is not entered. */
        __atomic_fetch_add(&g_stray, 1, __ATOMIC_RELAXED);
        return;
    }
    if (!iron_thread_adopt()) {
        __atomic_fetch_add(&g_adopt_failed, 1, __ATOMIC_RELAXED);
        return;
    }
    Iron_String s;
    if (!iron_string_from_utf16(&s, text, units))       /* s is the empty string then */
        __atomic_fetch_add(&g_convert_failed, 1, __ATOMIC_RELAXED);
    Handler fn = (Handler)(void *)g_handler.fn;
    t_in_callback++;
    fn(g_handler.env, kind, thread, sequence, a, b, price, s, tick);
    t_in_callback--;
    iron_string_release(&s);
    __atomic_fetch_add(&g_delivered, 1, __ATOMIC_RELAXED);
}

static int wide_length(const SbWide *s, int limit) {
    int n = 0;
    while (n < limit && s[n]) n++;
    return n;
}

static void SB_CALL on_quote(const SbQuote *quote, SbSource source, SbInstrument instrument,
                             const SbWide *symbol) {
    int64_t tick = ticks();
    /* The packed record is read here, through the C declaration. The
     * by-value copy of the instrument must agree with the one at offset 1. */
    SbQuote q = *quote;
    int64_t code = q.version == 1 && q.instrument.code == instrument.code
                   && q.instrument.tick_size == instrument.tick_size ? instrument.code : -1;
    deliver(source.kind, source.thread, q.sequence, code,
            (int64_t)q.quantity | (int64_t)q.flags << 32, q.price, symbol, wide_length(symbol, 64), tick);
}

static void SB_CALL on_text(SbSource source, int64_t sequence, const SbWide *text, int32_t units) {
    deliver(source.kind, source.thread, sequence, units, 0, 0.0, text, units, ticks());
}

/* The last order state the library reported. Written on the library's
 * order thread only, and read by sbLastOrder after sbClose has joined it. */
static SbOrderState g_last_order;

static void SB_CALL on_order(SbOrderState state, const SbWide *account) {
    int64_t tick = ticks();
    g_last_order = state;
    deliver(2, g_order_thread, state.sequence, state.order_id,
            (int64_t)state.state | (int64_t)state.filled << 8, state.average_price,
            account, wide_length(account, 8), tick);
}

static void SB_CALL on_status(SbSource source, int32_t code, int64_t sequence) {
    deliver(source.kind, source.thread, sequence, code, 0, 0.0, NULL, 0, ticks());
}

static int64_t open_locked(const char *path, Iron_Closure handler, int64_t threads, int64_t rate,
                           int64_t text_every, int64_t heartbeat_ms) {
    switch (iron_library_open(&g_library, path, g_exports, sizeof g_exports / sizeof g_exports[0])) {
    case IRON_LIBRARY_OK: break;
    case IRON_LIBRARY_ALREADY_OPEN: return OPEN_TWICE;   /* the first open's error text is left alone */
    case IRON_LIBRARY_NO_EXPORT: set_error(iron_library_error(&g_library)); return OPEN_NO_EXPORT;
    case IRON_LIBRARY_BAD_PATH: set_error(iron_library_error(&g_library)); return OPEN_BAD_PATH;
    default: set_error(iron_library_error(&g_library)); return OPEN_NO_LIBRARY;
    }
    QueryPerformanceFrequency(&g_frequency);
    SbCallbacks callbacks = { sizeof callbacks, on_quote, on_text, on_order, on_status };
    SbConfig config = { sizeof config, (int32_t)threads, (int32_t)rate, (int32_t)text_every,
                        (int32_t)heartbeat_ms };
    /* The registration owns a share of the handler from before the first
     * callback can arrive until after the last one has returned. */
    g_handler = handler;
    iron_closure_retain(g_handler);
    g_order_thread = threads;
    g_delivered = g_stray = g_adopt_failed = g_convert_failed = 0;
    __atomic_store_n(&g_active, 1, __ATOMIC_SEQ_CST);
    /* The library is open for guarded calls once iron_library_open
     * returned: callbacks begin before SbInitialize returns, and a
     * callback may call the library. */
    int32_t rc = SB_ERR_STATE;
    if (call_begin()) {
        rc = g_initialize(&callbacks, &config);
        call_end();
    }
    if (rc != SB_OK) {
        __atomic_store_n(&g_active, 0, __ATOMIC_SEQ_CST);
        iron_library_close(&g_library);
        iron_closure_release(g_handler);
        g_handler.env = NULL;
        g_handler.fn = NULL;
        set_error("SbInitialize refused the configuration");
        return OPEN_REFUSED;
    }
    return OPEN_OK;
}

int64_t sbOpen(const char *path, Iron_Closure handler, int64_t threads, int64_t rate,
               int64_t text_every, int64_t heartbeat_ms) {
    if (t_in_callback || iron_library_in_call()) return OPEN_IN_CALLBACK;
    lifecycle_lock();
    int64_t rc = open_locked(path, handler, threads, rate, text_every, heartbeat_ms);
    lifecycle_unlock();
    return rc;
}

const char *sbLastError(void) { return g_error; }

/* SbFinalize joins the library's threads; callbacks keep arriving, and are
 * delivered, until it returns. Only then is the DLL unloaded and the
 * handler released. Returns the library's result, or 1 when the unload
 * failed. The guard is held across SbFinalize: it is a count, not a lock,
 * so a callback that calls the library meanwhile is not blocked, and a
 * second close on another thread cannot unload under it. */
static int64_t close_locked(void) {
    if (!call_begin()) return SB_ERR_STATE;
    int32_t rc = g_finalize(&g_stats);
    call_end();
    if (rc != SB_OK) return rc;
    int closed = iron_library_close(&g_library);
    if (closed != IRON_LIBRARY_OK && closed != IRON_LIBRARY_UNLOAD_FAILED) return SB_ERR_STATE;
    __atomic_store_n(&g_active, 0, __ATOMIC_SEQ_CST);
    iron_closure_release(g_handler);
    g_handler.env = NULL;
    g_handler.fn = NULL;
    return closed == IRON_LIBRARY_OK ? SB_OK : 1;
}

/* From a callback, or from inside any guarded call, close is refused
 * before SbFinalize: the unload would remove the code the callback
 * returns into, and a finalise that close then refused cannot be undone. */
int64_t sbClose(void) {
    if (t_in_callback || iron_library_in_call()) return SB_ERR_IN_CALLBACK;
    lifecycle_lock();
    int64_t rc = close_locked();
    lifecycle_unlock();
    return rc;
}

/* The library's naturally aligned record, by value, as the Iron object
 * SbOrderState mirrors it. Call it after sbClose. */
SbOrderState sbLastOrder(void) { return g_last_order; }

int64_t sbSubscribe(const char *symbol) {
    SbWide wide[64];
    int64_t n = iron_utf16_from_utf8(symbol, IRON_NUL_TERMINATED, true, wide, 64);
    if (n < 0 || n > 64) return SB_ERR_ARGUMENT;
    if (!call_begin()) return SB_ERR_STATE;
    int32_t rc = g_subscribe(wide);
    call_end();
    return rc;
}

/* A counted buffer out: the units without the terminator (0 for the
 * empty label, which is a success). */
int64_t sbSetLabel(const char *text) {
    SbWide wide[64];
    int64_t units = iron_utf16_from_utf8(text, IRON_NUL_TERMINATED, false, wide, 64);
    if (units < 0 || units > 64) return SB_ERR_ARGUMENT;
    if (!call_begin()) return SB_ERR_STATE;
    int32_t rc = g_set_label(wide, (int32_t)units);
    call_end();
    return rc;
}

/* A counted buffer in: ask for the size, then fill exactly that. The
 * result is copied by Iron before this thread can call again. */
const char *sbLabel(void) {
    static _Thread_local char utf8[200];
    SbWide wide[64];
    utf8[0] = 0;
    if (!call_begin()) return utf8;
    int units = g_get_label(NULL, 0);
    /* The label can change between the two calls: only a fill of the size
     * that was asked for is used. */
    int filled = units > 0 && units <= 64 && g_get_label(wide, units) == units;
    call_end();
    if (!filled) return utf8;
    /* An extern func returns a C string: the converted text is copied out
     * when it fits, and invalid or oversized text is the empty one. */
    Iron_String s;
    if (iron_string_from_utf16(&s, wide, units) && iron_string_byte_len(&s) < sizeof utf8) {
        const char *p = iron_string_cstr(&s);
        size_t n = iron_string_byte_len(&s);
        for (size_t i = 0; i < n; i++) utf8[i] = p[i];
        utf8[n] = 0;
    }
    iron_string_release(&s);
    return utf8;
}

/* Legal only inside a callback: the sequence of the calling thread's last
 * quote, or the library's error. */
int64_t sbSnapshot(void) {
    SbQuote q;
    if (!call_begin()) return SB_ERR_STATE;
    int32_t rc = g_snapshot(&q);
    call_end();
    return rc == SB_OK ? q.sequence : rc;
}

int64_t sbSendOrder(int64_t side, int64_t code, double price, int64_t quantity, const char *account) {
    SbOrder order = {0};
    order.side = (uint8_t)side;
    order.code = code;
    order.price = price;
    order.quantity = (int32_t)quantity;
    int64_t n = iron_utf16_from_utf8(account, IRON_NUL_TERMINATED, true, order.account, 8);
    if (n < 0 || n > 8) return SB_ERR_ARGUMENT;
    if (!call_begin()) return SB_ERR_STATE;
    int64_t id = g_send_order(&order);
    call_end();
    return id;
}

int64_t sbCancelOrder(int64_t id) {
    if (!call_begin()) return SB_ERR_STATE;
    int32_t rc = g_cancel_order(id);
    call_end();
    return rc;
}

/* The runtime's UTF-16 conversions as built for Windows: 0 when every case
 * holds, otherwise the number of the first one that does not. */
int64_t sbTextSelfTest(void) {
    Iron_String s;
    static const SbWide lone[2] = { 'a', 0xD83D };
    if (iron_string_from_utf16(&s, lone, 2)) return 1;
    if (iron_string_byte_len(&s) != 0) return 2;
    iron_string_release(&s);
    static const SbWide pair[3] = { 0xD83D, 0xDCC8, 0x00E9 };       /* 📈 é */
    if (!iron_string_from_utf16(&s, pair, 3) || iron_string_byte_len(&s) != 6
        || iron_string_codepoint_count(&s) != 2) return 3;
    const unsigned char *p = (const unsigned char *)iron_string_cstr(&s);
    if (p[0] != 0xF0 || p[3] != 0x88 || p[4] != 0xC3 || p[5] != 0xA9) return 4;
    iron_string_release(&s);
    static const SbWide zero[3] = { 'x', 0, 'y' };
    if (!iron_string_from_utf16(&s, zero, 3) || iron_string_byte_len(&s) != 3
        || iron_string_cstr(&s)[1] != 0) return 5;
    iron_string_release(&s);
    if (!iron_string_from_utf16(&s, zero, IRON_NUL_TERMINATED) || iron_string_byte_len(&s) != 1) return 6;
    iron_string_release(&s);
    const char *text = "a\xC3\xA9\xF0\x9F\x93\x88";                   /* a é 📈: 4 units */
    if (iron_utf16_from_utf8(text, IRON_NUL_TERMINATED, false, NULL, 0) != 4) return 7;
    SbWide buf[6] = { 0xAAAA, 0xAAAA, 0xAAAA, 0xAAAA, 0xAAAA, 0xAAAA };
    if (iron_utf16_from_utf8(text, IRON_NUL_TERMINATED, true, buf, 4) != 5) return 8;
    for (int i = 0; i < 6; i++) if (buf[i] != 0xAAAA) return 9;    /* short buffer untouched */
    if (iron_utf16_from_utf8(text, IRON_NUL_TERMINATED, true, buf, 6) != 5) return 10;
    if (buf[0] != 'a' || buf[1] != 0x00E9 || buf[2] != 0xD83D || buf[3] != 0xDCC8 || buf[4] != 0
        || buf[5] != 0xAAAA) return 11;
    if (iron_utf16_from_utf8("\xED\xA0\x80", 3, false, buf, 6) != -1) return 12;    /* a surrogate */
    if (iron_utf16_from_utf8("\xC0\x80", 2, false, buf, 6) != -1) return 13;        /* overlong */
    if (buf[0] != 'a') return 14;                                   /* errors write nothing */
    if (iron_utf16_from_utf8("a\0b", 3, true, buf, 6) != -1) return 15;
    if (iron_utf16_from_utf8("a\0b", 3, false, buf, 6) != 3 || buf[1] != 0) return 16;
    if (iron_utf16_from_utf8("", IRON_NUL_TERMINATED, false, buf, 6) != 0) return 17;
    return 0;
}

/* The library's own counts: live while it runs, final after sbClose. */
int64_t sbStat(int64_t which, int64_t index) {
    SbStats live;
    const SbStats *s = &g_stats;
    if (call_begin()) {
        if (g_get_stats(&live) == SB_OK) s = &live;
        call_end();
    }
    switch (which) {
    case 0: return index >= 0 && index < SB_MAX_THREADS ? s->sent[index] : -1;
    case 1: return s->quotes;
    case 2: return s->texts;
    case 3: return s->order_events;
    case 4: return s->statuses;
    case 5: return s->during_finalize;
    case 6: return s->refused_in_callback;
    case 7: return s->refused_outside_callback;
    case 8: return s->orders_taken;
    case 9: return s->orders_terminal;
    case 10: return s->callback_ns_total;
    case 11: return s->callback_ns_max;
    case 12: return index >= 0 && index < SB_LATENCY_BUCKETS ? s->callback_latency[index] : -1;
    case 13: return s->run_ns;
    case 20: return __atomic_load_n(&g_delivered, __ATOMIC_RELAXED);
    case 21: return __atomic_load_n(&g_stray, __ATOMIC_RELAXED);
    case 22: return __atomic_load_n(&g_adopt_failed, __ATOMIC_RELAXED);
    case 23: return __atomic_load_n(&g_convert_failed, __ATOMIC_RELAXED);
    }
    return -1;
}

/* Wine 9 answers GetProcessHandleCount with 0; the system handle table,
 * which it does implement, is counted for this process instead. */
typedef struct { void *object; size_t pid; size_t handle; uint32_t access; uint16_t trace, type;
                 uint32_t attributes, reserved; } SystemHandle;
static int64_t count_handles(void) {
    uint32_t size = 1u << 16, needed = 0;
    size_t pid = GetCurrentProcessId();
    for (int attempt = 0; attempt < 8; attempt++) {
        size_t *table = malloc(size);
        if (!table) return -1;
        int32_t status = NtQuerySystemInformation(64 /* SystemExtendedHandleInformation */, table, size, &needed);
        if (status == 0) {
            const SystemHandle *h = (const SystemHandle *)(table + 2);
            int64_t mine = 0;
            for (size_t i = 0; i < table[0]; i++) mine += h[i].pid == pid;
            free(table);
            return mine;
        }
        free(table);
        if ((uint32_t)status != 0xC0000004u) return -1;       /* STATUS_INFO_LENGTH_MISMATCH */
        size = needed > size ? needed + 4096 : size * 2;
    }
    return -1;
}

/* 0 working set, 1 private bytes, 2 open handles. */
int64_t sbProcess(int64_t which) {
    if (which == 2) {
        uint32_t handles = 0;
        if (GetProcessHandleCount(GetCurrentProcess(), &handles) && handles) return (int64_t)handles;
        return count_handles();
    }
    ProcessMemory m = {0};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m)) return -1;
    return (int64_t)(which == 0 ? m.WorkingSetSize : m.PrivateUsage);
}

/* Delivery delay, callback entry to receipt by the consumer, in
 * microseconds. One thread records; read after it has finished. */
#define DELAY_BINS 100000
static uint64_t g_delay[DELAY_BINS + 1], g_delay_samples, g_delay_max;

void sbRecordDelay(int64_t tick) {
    uint64_t us = (uint64_t)((double)(ticks() - tick) * 1e6 / (double)g_frequency);
    g_delay[us < DELAY_BINS ? us : DELAY_BINS]++;
    if (us > g_delay_max) g_delay_max = us;
    g_delay_samples++;
}

/* Nearest-rank percentile; 100 is the exact maximum. */
int64_t sbDelay(int64_t percent) {
    if (percent >= 100 || !g_delay_samples) return (int64_t)g_delay_max;
    uint64_t rank = (g_delay_samples * (uint64_t)percent + 99) / 100, seen = 0;
    for (unsigned i = 0; i <= DELAY_BINS; i++) {
        seen += g_delay[i];
        if (seen >= rank) return i < DELAY_BINS ? (int64_t)i : (int64_t)g_delay_max;
    }
    return (int64_t)g_delay_max;
}
