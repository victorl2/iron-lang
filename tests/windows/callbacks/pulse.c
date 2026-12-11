/* Synthetic DLL. All pointers handed to the client expire on return. */
#include "pulse.h"
#include <string.h>
#include <wchar.h>

#define API __declspec(dllexport)
static PulseTick tick;
static PulseNotice notice;
static const wchar_t symbol[] = L"Long-lived synthetic quote \u00e9 \U0001F4C8";
static HANDLE workers[3], subscribed, stopping;
static int rates[3];
static int64_t counts[3];

static void quote(int stream) {
    int64_t seq = counts[stream]++;
    PulseKey key = {stream, stream + 0.5};
    PulseQuote q = {1, key, INT64_C(5000000000) + seq, seq + 0.25};
    wchar_t temporary[sizeof symbol / sizeof *symbol];
    memcpy(temporary, symbol, sizeof symbol);
    tick(&q, key, temporary, q.price + key.weight);
    memset(temporary, 0, sizeof temporary);
}

static DWORD WINAPI pump(void *arg) {
    int stream = (int)(intptr_t)arg;
    if (WaitForSingleObject(subscribed, INFINITE) != WAIT_OBJECT_0) return 1;
    if (WaitForSingleObject(stopping, 0) == WAIT_OBJECT_0) return 0;
    ULONGLONG start = GetTickCount64();
    int64_t scheduled = 0;
    if (stream == 0)
        for (int i = 0; i < 256; i++) quote(stream);
    while (WaitForSingleObject(stopping, 1) == WAIT_TIMEOUT) {
        int64_t due = (int64_t)(GetTickCount64() - start) * rates[stream] / 1000;
        while (scheduled < due) { quote(stream); scheduled++; }
    }
    quote(stream);  /* still on the producer thread, inside finalize */
    notice(5 + stream, 0);
    return 0;
}

static DWORD WINAPI once(void *arg) {
    notice(3, (intptr_t)arg);
    return 0;
}

API int WINAPI PulseInit(PulseTick on_tick, PulseNotice on_notice, const int *per_second) {
    tick = on_tick;
    notice = on_notice;
    /* Join each before starting the next. No other callback can acquire
     * its Iron stack number between the two. */
    for (int i = 0; i < 2; i++) {
        HANDLE thread = CreateThread(NULL, 0, once, (void *)(intptr_t)i, 0, NULL);
        if (!thread) return 0;
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
    subscribed = CreateEventW(NULL, TRUE, FALSE, NULL);
    stopping = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!subscribed || !stopping) goto failed;
    for (int i = 0; i < 3; i++) {
        rates[i] = per_second[i];
        workers[i] = CreateThread(NULL, 0, pump, (void *)(intptr_t)i, 0, NULL);
        if (!workers[i]) goto failed;
    }
    return 1;
failed:
    if (stopping) SetEvent(stopping);
    if (subscribed) SetEvent(subscribed);
    for (int i = 0; i < 3 && workers[i]; i++) {
        WaitForSingleObject(workers[i], INFINITE);
        CloseHandle(workers[i]);
    }
    if (stopping) CloseHandle(stopping);
    if (subscribed) CloseHandle(subscribed);
    return 0;
}

API int WINAPI PulseSubscribe(const wchar_t *name) {
    return wcscmp(symbol, name) == 0 && SetEvent(subscribed);
}

API int WINAPI PulseFill(wchar_t *out, int capacity) {
    int needed = sizeof symbol / sizeof *symbol;
    if (capacity >= needed) memcpy(out, symbol, sizeof symbol);
    return needed;  /* UTF-16 code units, including NUL */
}

API void WINAPI PulseEcho(void) { notice(4, 0); }

API int64_t WINAPI PulseFinalize(void) {
    SetEvent(stopping);
    if (WaitForMultipleObjects(3, workers, TRUE, INFINITE) != WAIT_OBJECT_0) return -1;
    for (int i = 0; i < 3; i++) CloseHandle(workers[i]);
    CloseHandle(stopping);
    CloseHandle(subscribed);
    return counts[0] + counts[1] + counts[2] + 6; /* two short threads, echo, three final notices */
}
