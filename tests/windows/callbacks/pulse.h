#ifndef IRON_TEST_PULSE_H
#define IRON_TEST_PULSE_H
#include <windows.h>
#include <stdint.h>
#include <stddef.h>

typedef struct { int64_t stream; double weight; } PulseKey;
#pragma pack(push, 1)
typedef struct {
    uint8_t version;
    PulseKey key;
    int64_t sequence;
    double price;
} PulseQuote;
#pragma pack(pop)

_Static_assert(sizeof(void *) == 8 && sizeof(wchar_t) == 2, "Win64 ABI");
_Static_assert(sizeof(PulseKey) == 16 && _Alignof(PulseKey) == 8, "natural alignment");
_Static_assert(offsetof(PulseQuote, sequence) == 17 && sizeof(PulseQuote) == 33, "wire layout");

typedef void (WINAPI *PulseTick)(const PulseQuote *, PulseKey, const wchar_t *, double);
typedef void (WINAPI *PulseNotice)(int64_t, int64_t);
typedef int (WINAPI *PulseInitFn)(PulseTick, PulseNotice, const int *);
typedef int (WINAPI *PulseSubscribeFn)(const wchar_t *);
typedef int (WINAPI *PulseFillFn)(wchar_t *, int);
typedef void (WINAPI *PulseEchoFn)(void);
typedef int64_t (WINAPI *PulseFinalizeFn)(void);
#endif
