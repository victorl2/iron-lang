/* standin.c: a synthetic market-data and order-routing DLL (see standin.h).
 * Built with MinGW-w64:
 *   x86_64-w64-mingw32-gcc -std=c17 -O2 -shared -static-libgcc standin.c -o standin.dll
 * -DSB_OMIT_CANCEL builds the variant without SbCancelOrder, for the
 * missing-export test; with -DSB_OMIT_STATS as well, SbGetStats is missing
 * too, for the test that names every missing export. */
#include <windows.h>
#include <string.h>
#include "standin.h"

#define EXPORT __declspec(dllexport)
#define MAX_ORDERS 1024

typedef struct {
    int64_t id;
    SbOrder order;
    int     phase;                     /* 0 free, 1 new, 2 resting */
    int     cancel;
} OrderSlot;

static SbCallbacks g_cb;
static SbConfig g_cfg;
static volatile LONG g_running, g_stop;
static LARGE_INTEGER g_freq, g_start;
static HANDLE g_threads[SB_MAX_QUOTE_THREADS + 2];
static int g_thread_count;
static SRWLOCK g_text_lock = SRWLOCK_INIT;
static SbWide g_symbol[64] = {'-', 0};
static SbWide g_label[64];
static int g_label_units;

static CRITICAL_SECTION g_order_lock;
static CONDITION_VARIABLE g_order_wake;
static OrderSlot g_orders[MAX_ORDERS];
static int64_t g_next_order;

/* Counters. Each thread number is written by one thread at a time; the
 * rest are interlocked. */
static volatile LONG64 g_sent[SB_MAX_THREADS], g_seq[SB_MAX_THREADS];
static volatile LONG64 g_quotes, g_texts, g_order_events, g_statuses, g_during_finalize;
static volatile LONG64 g_refused_in, g_refused_out, g_orders_taken, g_orders_terminal;
static volatile LONG64 g_cb_ns_total, g_cb_ns_max, g_latency[SB_LATENCY_BUCKETS];

/* Per-thread state lives in Win32 TLS slots: nothing is allocated for a
 * thread, so the short-lived heartbeat threads cost the process nothing. */
static DWORD g_tls_depth = TLS_OUT_OF_INDEXES;   /* callbacks active on this thread */
static DWORD g_tls_quote = TLS_OUT_OF_INDEXES;   /* quote thread number + 1 */
static SbQuote g_last[SB_MAX_QUOTE_THREADS];     /* each written by its own thread */

static INT_PTR depth(void) { return (INT_PTR)TlsGetValue(g_tls_depth); }
static void set_depth(INT_PTR d) { TlsSetValue(g_tls_depth, (LPVOID)d); }

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)instance; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_tls_depth = TlsAlloc();
        g_tls_quote = TlsAlloc();
        if (g_tls_depth == TLS_OUT_OF_INDEXES || g_tls_quote == TLS_OUT_OF_INDEXES) return FALSE;
    } else if (reason == DLL_PROCESS_DETACH) {
        TlsFree(g_tls_depth);
        TlsFree(g_tls_quote);
    }
    return TRUE;
}

static int64_t now_ticks(void) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
static int64_t ticks_to_ns(int64_t ticks) {
    return (int64_t)((double)ticks * 1e9 / (double)g_freq.QuadPart);
}

static int64_t enter(void) {
    if (g_stop) InterlockedIncrement64(&g_during_finalize);
    set_depth(depth() + 1);
    return now_ticks();
}
static void leave(int thread, int64_t began, volatile LONG64 *kind) {
    int64_t ns = ticks_to_ns(now_ticks() - began);
    set_depth(depth() - 1);
    InterlockedIncrement64(&g_sent[thread]);
    InterlockedIncrement64(kind);
    InterlockedAdd64(&g_cb_ns_total, ns);
    int64_t seen = g_cb_ns_max;
    while (ns > seen) {
        int64_t was = InterlockedCompareExchange64(&g_cb_ns_max, ns, seen);
        if (was == seen) break;
        seen = was;
    }
    int bucket = 0;
    for (int64_t limit = 1000; bucket < SB_LATENCY_BUCKETS - 1 && ns >= limit; limit *= 10) bucket++;
    InterlockedIncrement64(&g_latency[bucket]);
}

static void fire_status(int thread, int code) {
    SbSource src = { thread, 3 };
    int64_t seq = g_seq[thread]++;
    int64_t began = enter();
    g_cb.status(src, code, seq);
    leave(thread, began, &g_statuses);
}

static int digits(SbWide *out, int64_t v) {
    SbWide tmp[24];
    int n = 0;
    do { tmp[n++] = (SbWide)('0' + v % 10); v /= 10; } while (v);
    for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    return n;
}

static void fire_text(int thread) {
    /* "T<thread>:<sequence> é📈" with no terminator; the units after the
     * counted text are not NUL, so a reader that ignores the count shows. */
    SbWide buf[64];
    int64_t seq = g_seq[thread]++;
    int n = 0;
    buf[n++] = 'T';
    n += digits(buf + n, thread);
    buf[n++] = ':';
    n += digits(buf + n, seq);
    buf[n++] = ' ';
    buf[n++] = 0x00E9;
    buf[n++] = 0xD83D;
    buf[n++] = 0xDCC8;
    for (int i = n; i < 64; i++) buf[i] = 'X';
    SbSource src = { thread, 1 };
    int64_t began = enter();
    g_cb.text(src, seq, buf, n);
    leave(thread, began, &g_texts);
}

static void fire_quote(int thread, const SbWide *symbol) {
    int64_t seq = g_seq[thread]++;
    SbQuote q;
    q.version = 1;
    q.instrument.code = 1000 + thread;
    q.instrument.tick_size = 0.25;
    q.sequence = seq;
    q.price = (double)(seq % 1000) * 0.25 + (double)thread;
    q.quantity = (int32_t)(seq % 97) + 1;
    q.flags = (uint16_t)(seq & 0xffff);
    g_last[thread] = q;
    SbSource src = { thread, 0 };
    int64_t began = enter();
    g_cb.quote(&q, src, q.instrument, symbol);
    leave(thread, began, &g_quotes);
}

static DWORD WINAPI quote_thread(LPVOID arg) {
    int thread = (int)(INT_PTR)arg;
    SbWide symbol[64];
    TlsSetValue(g_tls_quote, (LPVOID)(INT_PTR)(thread + 1));
    fire_status(thread, SB_STATUS_THREAD_START);
    int64_t began = now_ticks(), produced = 0, since_text = 0;
    int rate = g_cfg.rate_per_thread;
    while (!g_stop) {
        int64_t due;
        if (rate > 0) {
            double elapsed = (double)(now_ticks() - began) / (double)g_freq.QuadPart;
            due = (int64_t)(elapsed * rate) - produced;
            if (due <= 0) { Sleep(1); continue; }
            /* A stalled consumer is not answered with an unbounded burst. */
            if (due > rate) { produced += due - rate; due = rate; }
        } else {
            due = 256;
        }
        AcquireSRWLockShared(&g_text_lock);
        memcpy(symbol, g_symbol, sizeof symbol);
        ReleaseSRWLockShared(&g_text_lock);
        /* The stop flag is read once per batch, so callbacks begin after
         * SbFinalize was entered: the race the caller must survive. */
        for (int64_t i = 0; i < due; i++) {
            fire_quote(thread, symbol);
            produced++;
            if (g_cfg.text_every > 0 && ++since_text == g_cfg.text_every) {
                since_text = 0;
                fire_text(thread);
            }
        }
    }
    fire_status(thread, SB_STATUS_THREAD_END);
    return 0;
}

static void fire_order(const OrderSlot *o, int state, int filled) {
    int thread = g_cfg.quote_threads;
    SbOrderState st;
    st.order_id = o->id;
    st.state = state;
    st.filled = filled;
    st.average_price = filled ? o->order.price : 0.0;
    st.sequence = g_seq[thread]++;
    SbWide account[8];
    memcpy(account, o->order.account, sizeof account);
    int64_t began = enter();
    g_cb.order(st, account);
    leave(thread, began, &g_order_events);
    if (state >= SB_ORDER_FILLED) InterlockedIncrement64(&g_orders_terminal);
}

static DWORD WINAPI order_thread(LPVOID arg) {
    (void)arg;
    int thread = g_cfg.quote_threads;
    fire_status(thread, SB_STATUS_THREAD_START);
    for (;;) {
        int stopping = g_stop;
        int worked = 0;
        for (int i = 0; i < MAX_ORDERS; i++) {
            EnterCriticalSection(&g_order_lock);
            OrderSlot o = g_orders[i];
            int act = 0;                /* 1 accept, 2 reject, 3 cancel */
            if (o.phase == 1) {
                act = stopping ? 2 : 1;
                g_orders[i].phase = (act == 1 && o.order.side == SB_SIDE_RESTING) ? 2 : 0;
            } else if (o.phase == 2 && (o.cancel || stopping)) {
                act = 3;
                g_orders[i].phase = 0;
            }
            LeaveCriticalSection(&g_order_lock);
            if (!act) continue;
            worked = 1;
            /* Callbacks run outside the lock: the consumer may be slow. */
            if (act == 2) {
                fire_order(&o, SB_ORDER_REJECTED, 0);
            } else if (act == 3) {
                fire_order(&o, SB_ORDER_CANCELLED, 0);
            } else {
                fire_order(&o, SB_ORDER_ACCEPTED, 0);
                if (o.order.side != SB_SIDE_RESTING) {
                    if (o.order.quantity > 1) fire_order(&o, SB_ORDER_PARTIAL, o.order.quantity / 2);
                    fire_order(&o, SB_ORDER_FILLED, o.order.quantity);
                }
            }
        }
        if (stopping && !worked) break;
        if (!worked) {
            EnterCriticalSection(&g_order_lock);
            SleepConditionVariableCS(&g_order_wake, &g_order_lock, 2);
            LeaveCriticalSection(&g_order_lock);
        }
    }
    fire_status(thread, SB_STATUS_THREAD_END);
    return 0;
}

static DWORD WINAPI heartbeat_once(LPVOID arg) {
    (void)arg;
    fire_status(g_cfg.quote_threads + 1, SB_STATUS_HEARTBEAT);
    return 0;
}

/* A new operating-system thread for every heartbeat: what a library that
 * uses a thread pool, or reconnects, does to the program's per-thread state. */
static DWORD WINAPI heartbeat_thread(LPVOID arg) {
    (void)arg;
    while (!g_stop) {
        HANDLE h = CreateThread(NULL, 0, heartbeat_once, NULL, 0, NULL);
        if (h) {
            WaitForSingleObject(h, INFINITE);
            CloseHandle(h);
        }
        for (int waited = 0; waited < g_cfg.heartbeat_ms && !g_stop; waited += 5) Sleep(5);
    }
    return 0;
}

static void fill_stats(SbStats *out) {
    memset(out, 0, sizeof *out);
    out->size = sizeof *out;
    out->threads = g_cfg.quote_threads + 3;
    for (int i = 0; i < SB_MAX_THREADS; i++) out->sent[i] = g_sent[i];
    out->quotes = g_quotes;
    out->texts = g_texts;
    out->order_events = g_order_events;
    out->statuses = g_statuses;
    out->during_finalize = g_during_finalize;
    out->refused_in_callback = g_refused_in;
    out->refused_outside_callback = g_refused_out;
    out->orders_taken = g_orders_taken;
    out->orders_terminal = g_orders_terminal;
    out->callback_ns_total = g_cb_ns_total;
    out->callback_ns_max = g_cb_ns_max;
    for (int i = 0; i < SB_LATENCY_BUCKETS; i++) out->callback_latency[i] = g_latency[i];
    out->run_ns = ticks_to_ns(now_ticks() - g_start.QuadPart);
}

static int refuse_in_callback(void) {
    if (!depth()) return 0;
    InterlockedIncrement64(&g_refused_in);
    return 1;
}

EXPORT int32_t SB_CALL SbInitialize(const SbCallbacks *callbacks, const SbConfig *config) {
    if (refuse_in_callback()) return SB_ERR_IN_CALLBACK;
    if (!callbacks || !config || callbacks->size != sizeof *callbacks || config->size != sizeof *config
        || !callbacks->quote || !callbacks->text || !callbacks->order || !callbacks->status
        || config->quote_threads < 1 || config->quote_threads > SB_MAX_QUOTE_THREADS
        || config->rate_per_thread < 0 || config->text_every < 0 || config->heartbeat_ms < 0)
        return SB_ERR_ARGUMENT;
    if (InterlockedCompareExchange(&g_running, 1, 0) != 0) return SB_ERR_STATE;
    g_cb = *callbacks;
    g_cfg = *config;
    g_stop = 0;
    for (int i = 0; i < SB_MAX_THREADS; i++) { g_sent[i] = 0; g_seq[i] = 0; }
    g_quotes = g_texts = g_order_events = g_statuses = g_during_finalize = 0;
    g_refused_in = g_refused_out = g_orders_taken = g_orders_terminal = 0;
    g_cb_ns_total = g_cb_ns_max = 0;
    for (int i = 0; i < SB_LATENCY_BUCKETS; i++) g_latency[i] = 0;
    memset(g_orders, 0, sizeof g_orders);
    g_next_order = 0;
    InitializeCriticalSection(&g_order_lock);
    InitializeConditionVariable(&g_order_wake);
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_start);
    g_thread_count = 0;
    for (int i = 0; i < config->quote_threads; i++)
        g_threads[g_thread_count++] = CreateThread(NULL, 0, quote_thread, (LPVOID)(INT_PTR)i, 0, NULL);
    g_threads[g_thread_count++] = CreateThread(NULL, 0, order_thread, NULL, 0, NULL);
    if (config->heartbeat_ms > 0)
        g_threads[g_thread_count++] = CreateThread(NULL, 0, heartbeat_thread, NULL, 0, NULL);
    for (int i = 0; i < g_thread_count; i++) {
        if (g_threads[i]) continue;
        /* Out of threads: stop what did start and report it. */
        g_stop = 1;
        for (int j = 0; j < g_thread_count; j++) {
            if (!g_threads[j]) continue;
            WaitForSingleObject(g_threads[j], INFINITE);
            CloseHandle(g_threads[j]);
        }
        DeleteCriticalSection(&g_order_lock);
        g_running = 0;
        return SB_ERR_STATE;
    }
    return SB_OK;
}

EXPORT int32_t SB_CALL SbSubscribe(const SbWide *symbol) {
    if (refuse_in_callback()) return SB_ERR_IN_CALLBACK;
    if (!g_running) return SB_ERR_STATE;
    if (!symbol) return SB_ERR_ARGUMENT;
    int n = 0;
    while (n < 64 && symbol[n]) n++;
    if (n == 0 || n == 64) return SB_ERR_ARGUMENT;
    AcquireSRWLockExclusive(&g_text_lock);
    memcpy(g_symbol, symbol, (size_t)(n + 1) * sizeof(SbWide));
    ReleaseSRWLockExclusive(&g_text_lock);
    return SB_OK;
}

EXPORT int32_t SB_CALL SbSetLabel(const SbWide *text, int32_t units) {
    if (!text || units < 0 || units > 64) return SB_ERR_ARGUMENT;
    AcquireSRWLockExclusive(&g_text_lock);
    memcpy(g_label, text, (size_t)units * sizeof(SbWide));
    g_label_units = units;
    ReleaseSRWLockExclusive(&g_text_lock);
    return SB_OK;
}

EXPORT int32_t SB_CALL SbGetLabel(SbWide *out, int32_t capacity) {
    AcquireSRWLockShared(&g_text_lock);
    int units = g_label_units;
    if (out && capacity >= units) memcpy(out, g_label, (size_t)units * sizeof(SbWide));
    ReleaseSRWLockShared(&g_text_lock);
    return units;
}

EXPORT int32_t SB_CALL SbSnapshot(SbQuote *out) {
    if (!depth()) {
        InterlockedIncrement64(&g_refused_out);
        return SB_ERR_NOT_IN_CALLBACK;
    }
    if (!out) return SB_ERR_ARGUMENT;
    INT_PTR quote = (INT_PTR)TlsGetValue(g_tls_quote);
    if (!quote || g_seq[quote - 1] < 2) return SB_ERR_STATE;   /* no quote from this thread yet */
    *out = g_last[quote - 1];
    return SB_OK;
}

EXPORT int64_t SB_CALL SbSendOrder(const SbOrder *order) {
    if (refuse_in_callback()) return SB_ERR_IN_CALLBACK;
    if (!g_running || g_stop) return SB_ERR_STATE;
    if (!order || order->side > SB_SIDE_RESTING || order->quantity < 1) return SB_ERR_ARGUMENT;
    int64_t id = SB_ERR_BUSY;
    EnterCriticalSection(&g_order_lock);
    /* Taken under the lock that the order thread's last pass takes, so an
     * order accepted here is always seen by that pass. */
    if (g_stop) {
        id = SB_ERR_STATE;
    } else {
        for (int i = 0; i < MAX_ORDERS; i++) {
            if (g_orders[i].phase) continue;
            id = ++g_next_order;
            g_orders[i].id = id;
            g_orders[i].order = *order;
            g_orders[i].order.account[7] = 0;
            g_orders[i].cancel = 0;
            g_orders[i].phase = 1;
            InterlockedIncrement64(&g_orders_taken);
            break;
        }
    }
    LeaveCriticalSection(&g_order_lock);
    WakeConditionVariable(&g_order_wake);
    return id;
}

#ifndef SB_OMIT_CANCEL
EXPORT int32_t SB_CALL SbCancelOrder(int64_t order_id) {
    if (refuse_in_callback()) return SB_ERR_IN_CALLBACK;
    if (!g_running) return SB_ERR_STATE;
    int32_t result = SB_ERR_STATE;
    EnterCriticalSection(&g_order_lock);
    for (int i = 0; i < MAX_ORDERS; i++) {
        if (!g_orders[i].phase || g_orders[i].id != order_id) continue;
        g_orders[i].cancel = 1;
        result = SB_OK;
        break;
    }
    LeaveCriticalSection(&g_order_lock);
    WakeConditionVariable(&g_order_wake);
    return result;
}
#endif

#ifndef SB_OMIT_STATS
EXPORT int32_t SB_CALL SbGetStats(SbStats *out) {
    if (!g_running) return SB_ERR_STATE;
    if (!out) return SB_ERR_ARGUMENT;
    fill_stats(out);
    return SB_OK;
}
#endif

EXPORT int32_t SB_CALL SbFinalize(SbStats *out) {
    if (refuse_in_callback()) return SB_ERR_IN_CALLBACK;
    if (!g_running) return SB_ERR_STATE;
    EnterCriticalSection(&g_order_lock);
    g_stop = 1;
    LeaveCriticalSection(&g_order_lock);
    WakeAllConditionVariable(&g_order_wake);
    for (int i = 0; i < g_thread_count; i++) {
        WaitForSingleObject(g_threads[i], INFINITE);
        CloseHandle(g_threads[i]);
    }
    fire_status(g_cfg.quote_threads + 2, SB_STATUS_FINALIZED);
    if (out) fill_stats(out);
    DeleteCriticalSection(&g_order_lock);
    g_running = 0;
    return SB_OK;
}
