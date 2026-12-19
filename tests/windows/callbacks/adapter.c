/* The only code that knows both ABIs. Keep the registration alive through
 * the join, including callbacks nested inside another call to the DLL. */
#include "pulse.h"
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime/iron_runtime.h"
/* The prototypes of the client's extern funcs and the C type of its
 * handler, written by `iron check --extern-header` (#2448). */
#include "client_extern.h"

/* Loaded, bound, guarded and unloaded with the runtime's helper (#1455). */
static Iron_Library library;
static PulseInitFn init_fn;
static PulseSubscribeFn subscribe_fn;
static PulseFillFn fill_fn;
static PulseEchoFn echo_fn;
static PulseFinalizeFn finish_fn;
static const Iron_LibraryExport exports[] = {
    IRON_LIBRARY_EXPORT("PulseInit", init_fn),
    IRON_LIBRARY_EXPORT("PulseSubscribe", subscribe_fn),
    IRON_LIBRARY_EXPORT("PulseFill", fill_fn),
    IRON_LIBRARY_EXPORT("PulseEcho", echo_fn),
    IRON_LIBRARY_EXPORT("PulseFinalize", finish_fn),
};
static Iron_Closure handler;
static bool adopt;
static uint32_t first_thread;
static LONG dropped;
static LARGE_INTEGER frequency;

static void require(bool ok, const char *why) {
    if (!ok) { fprintf(stderr, "callback fixture: %s\n", why); exit(2); }
}

static int64_t counter(void) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

/* `label` is the library's UTF-16 (NUL-terminated); it becomes an owned
 * Iron string once the thread is adopted. */
static void deliver(int64_t lane, int64_t seq, double price, const wchar_t *label, int64_t tick) {
    if (adopt) require(iron_thread_adopt(), "registering callback thread cleanup");
    if (lane == 3) {
        uint64_t scope = iron_stack_enter();
        uint32_t number = iron_stack_thread_no();
        if (seq == 0) first_thread = number;
        else {
            printf("stack numbers %u %u\n", first_thread, number);
            require((number == first_thread) == adopt, "thread exit recycling");
        }
        iron_stack_leave(scope);
    }
    IronExtern_feedOpen_callback fn;
    memcpy(&fn, &handler.fn, sizeof fn);
    Iron_String name;
    require(iron_string_from_utf16(&name, (const uint16_t *)label, label ? IRON_NUL_TERMINATED : 0),
            "UTF-16 callback");
    fn(handler.env, lane, seq, price, name, tick);
    iron_string_release(&name);
}

static void WINAPI on_tick(const PulseQuote *q, PulseKey key, const wchar_t *label, double weighted) {
    int64_t now = counter();
    require(q->version == 1 && q->key.stream == key.stream && q->key.weight == key.weight
            && weighted == q->price + key.weight, "packed and by-value arguments");
    deliver(key.stream, q->sequence, q->price, label, now);
}

static void WINAPI on_notice(int64_t stream, int64_t sequence) {
    deliver(stream, sequence, 0.0, NULL, counter());
}

bool feedOpen(Iron_Closure cb, bool adopt_threads, int64_t rate_percent) {
    require(rate_percent > 0 && rate_percent <= 1000, "rate must be 1..1000 percent");
    if (iron_library_open(&library, ".\\pulse.dll", exports, sizeof exports / sizeof exports[0])
        != IRON_LIBRARY_OK) {
        fprintf(stderr, "%s\n", iron_library_error(&library));
        return false;
    }
    handler = cb;
    iron_closure_retain(handler);
    adopt = adopt_threads;
    QueryPerformanceFrequency(&frequency);
    int scale = (int)rate_percent;
    const int rates[] = {84 * scale / 100, 467 * scale / 100, scale};
    bool started = false;
    if (iron_library_enter(&library)) {
        started = init_fn(on_tick, on_notice, rates);
        iron_library_leave(&library);
    }
    if (started) return true;
    iron_library_close(&library);
    iron_closure_release(handler);
    return false;
}

bool feedSubscribe(const char *symbol) {
    wchar_t wide[128];
    /* A result above the capacity means nothing was converted. */
    int64_t n = iron_utf16_from_utf8(symbol, IRON_NUL_TERMINATED, true, (uint16_t *)wide, 128);
    if (n < 0 || n > 128) return false;
    if (!iron_library_enter(&library)) return false;
    bool ok = subscribe_fn(wide);
    iron_library_leave(&library);
    return ok;
}

const char *feedLabel(void) {
    static char utf8[128];  /* called by the registering thread only; extern copies the result */
    wchar_t wide[64] = {L'!'};
    require(iron_library_enter(&library), "label of an open feed");
    int cap = fill_fn(NULL, 0);
    require(cap > 1 && cap <= 64 && fill_fn(wide, cap - 1) == cap && wide[0] == L'!',
            "short caller buffer");
    require(fill_fn(wide, cap) == cap && wide[cap-1] == 0, "exact caller buffer");
    iron_library_leave(&library);
    Iron_String text;
    require(iron_string_from_utf16(&text, (const uint16_t *)wide, cap - 1)
            && iron_string_byte_len(&text) < sizeof utf8, "filled UTF-16 text");
    memcpy(utf8, iron_string_cstr(&text), iron_string_byte_len(&text) + 1);
    iron_string_release(&text);
    return utf8;
}

void feedEcho(void) {
    if (!iron_library_enter(&library)) return;
    echo_fn();
    iron_library_leave(&library);
}

int64_t feedFinish(void) {
    require(iron_library_enter(&library), "finish an open feed");
    int64_t total = finish_fn();
    iron_library_leave(&library);
    require(iron_library_close(&library) == IRON_LIBRARY_OK, "unload after join");
    iron_closure_release(handler);
    return total;
}

void eventDropped(void) { InterlockedIncrement(&dropped); }
int64_t dropCount(void) { return InterlockedCompareExchange(&dropped, 0, 0); }

/* Fixed-size histogram. Sample at consumer receipt before inspecting fields.
 * Bins are microseconds; retain the exact maximum beyond the last bin. */
static uint64_t histogram[100001], samples, maximum;
void recordDelay(int64_t start) {
    uint64_t us = (uint64_t)(counter() - start) * 1000000 / frequency.QuadPart;
    histogram[us < 100000 ? us : 100000]++;
    if (us > maximum) maximum = us;
    samples++;
}

static uint64_t percentile(unsigned p) {
    uint64_t rank = (samples * p + 99) / 100, seen = 0;
    for (unsigned i = 0; i <= 100000; i++) {
        seen += histogram[i];
        if (seen >= rank) return i;
    }
    return maximum;
}

void reportDelay(void) {
    printf("delay_us samples=%llu p50=%llu p95=%llu p99=%llu max=%llu drops=%lld\n",
           samples, percentile(50), percentile(95), percentile(99), maximum, dropCount());
}

void feedWait(int64_t seconds) {
    require(seconds > 0 && seconds <= 3600, "duration must be 1..3600 seconds");
    for (int i = 0; i <= seconds; i++) {
        if (i % 30 == 0 || i == seconds) {
            PROCESS_MEMORY_COUNTERS_EX m = {0};
            require(K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&m,
                                            sizeof m) != 0, "process memory counters");
            printf("memory sec=%d private=%zu working_set=%zu\n", i,
                   (size_t)m.PrivateUsage, (size_t)m.WorkingSetSize);
            fflush(stdout);
        }
        if (i < seconds) Sleep(1000);
    }
}
