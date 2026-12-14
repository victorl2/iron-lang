/* standin.h: the interface of a synthetic market-data and order-routing
 * library. It is written for this test and stands in for the kind of
 * vendor DLL a trading program binds: it owns its threads, fires callbacks
 * from them at a high rate, and has calls that are only legal inside a
 * callback and calls that are only legal outside one.
 *
 * The header compiles with the Windows SDK, with MinGW-w64, and with no
 * system headers at all (the Iron adapter includes it that way). */
#ifndef IRON_TEST_STANDIN_H
#define IRON_TEST_STANDIN_H
#include <stdint.h>
#include <stddef.h>

#define SB_CALL __stdcall
typedef uint16_t SbWide;               /* one UTF-16 code unit */

enum {
    SB_OK = 0,
    SB_ERR_STATE = -1,                 /* not initialised, or already initialised */
    SB_ERR_IN_CALLBACK = -2,           /* the call is not allowed inside a callback */
    SB_ERR_NOT_IN_CALLBACK = -3,       /* the call is only allowed inside a callback */
    SB_ERR_ARGUMENT = -4,
    SB_ERR_BUFFER = -5,                /* the caller's buffer is too small */
    SB_ERR_BUSY = -6                   /* too many live orders */
};

enum { SB_ORDER_ACCEPTED = 1, SB_ORDER_PARTIAL = 2, SB_ORDER_FILLED = 3,
       SB_ORDER_CANCELLED = 4, SB_ORDER_REJECTED = 5 };
enum { SB_SIDE_BUY = 0, SB_SIDE_SELL = 1, SB_SIDE_RESTING = 2 };
enum { SB_STATUS_THREAD_START = 1, SB_STATUS_THREAD_END = 2, SB_STATUS_HEARTBEAT = 3,
       SB_STATUS_FINALIZED = 4 };

#define SB_MAX_QUOTE_THREADS 8
/* Thread numbers in callbacks: 0..quote_threads-1 are the quote threads,
 * then the order thread, the heartbeat threads (a new operating-system
 * thread for every heartbeat, all under one number) and the thread that
 * called SbFinalize. Each number carries its own sequence, starting at 0
 * and increasing by one with every callback of that number, in order. */
#define SB_MAX_THREADS (SB_MAX_QUOTE_THREADS + 3)
#define SB_LATENCY_BUCKETS 8           /* <1us <10us <100us <1ms <10ms <100ms <1s >=1s */

typedef struct { int32_t thread; int32_t kind; } SbSource;            /* 8 bytes, in a register */
typedef struct { int64_t code; double tick_size; } SbInstrument;      /* 16 bytes, by reference */
typedef struct {
    int64_t order_id;
    int32_t state;
    int32_t filled;
    double  average_price;
    int64_t sequence;
} SbOrderState;                                                       /* 32 bytes */

#pragma pack(push, 1)
typedef struct {
    uint8_t      version;
    SbInstrument instrument;           /* offset 1 */
    int64_t      sequence;             /* offset 17 */
    double       price;                /* offset 25 */
    int32_t      quantity;             /* offset 33 */
    uint16_t     flags;                /* offset 37 */
} SbQuote;                             /* 39 bytes */
typedef struct {
    uint8_t  side;
    int64_t  code;                     /* offset 1 */
    double   price;                    /* offset 9 */
    int32_t  quantity;                 /* offset 17 */
    SbWide   account[8];               /* offset 21, NUL-terminated */
} SbOrder;                             /* 37 bytes */
#pragma pack(pop)

_Static_assert(sizeof(void *) == 8, "Win64 only");
_Static_assert(sizeof(SbSource) == 8 && sizeof(SbInstrument) == 16 && sizeof(SbOrderState) == 32,
               "naturally aligned records");
_Static_assert(offsetof(SbQuote, instrument) == 1 && offsetof(SbQuote, sequence) == 17 &&
               offsetof(SbQuote, price) == 25 && offsetof(SbQuote, quantity) == 33 &&
               offsetof(SbQuote, flags) == 37 && sizeof(SbQuote) == 39, "packed quote");
_Static_assert(offsetof(SbOrder, code) == 1 && offsetof(SbOrder, account) == 21 &&
               sizeof(SbOrder) == 37, "packed order");

/* Text handed to a callback belongs to the library and is valid only until
 * the callback returns. `symbol` and `account` end with a NUL; `text` is
 * `units` code units long and has no terminator. */
typedef void (SB_CALL *SbQuoteCallback)(const SbQuote *quote, SbSource source,
                                        SbInstrument instrument, const SbWide *symbol);
typedef void (SB_CALL *SbTextCallback)(SbSource source, int64_t sequence,
                                       const SbWide *text, int32_t units);
typedef void (SB_CALL *SbOrderCallback)(SbOrderState state, const SbWide *account);
typedef void (SB_CALL *SbStatusCallback)(SbSource source, int32_t code, int64_t sequence);

typedef struct {
    uint32_t         size;
    SbQuoteCallback  quote;
    SbTextCallback   text;
    SbOrderCallback  order;
    SbStatusCallback status;
} SbCallbacks;

typedef struct {
    uint32_t size;
    int32_t  quote_threads;            /* 1..SB_MAX_QUOTE_THREADS */
    int32_t  rate_per_thread;          /* quote callbacks per second and thread; 0 is unthrottled */
    int32_t  text_every;               /* a text callback after this many quotes; 0 is never */
    int32_t  heartbeat_ms;             /* a short-lived thread this often; 0 is never */
} SbConfig;

typedef struct {
    uint32_t size;
    int32_t  threads;                              /* thread numbers in use */
    int64_t  sent[SB_MAX_THREADS];                 /* callbacks returned, by thread number */
    int64_t  quotes, texts, order_events, statuses;
    int64_t  during_finalize;                      /* callbacks begun after SbFinalize was entered */
    int64_t  refused_in_callback;                  /* calls answered SB_ERR_IN_CALLBACK */
    int64_t  refused_outside_callback;             /* calls answered SB_ERR_NOT_IN_CALLBACK */
    int64_t  orders_taken, orders_terminal;
    int64_t  callback_ns_total;                    /* time the library's threads spent inside callbacks */
    int64_t  callback_ns_max;
    int64_t  callback_latency[SB_LATENCY_BUCKETS];
    int64_t  run_ns;                               /* SbInitialize to the end of SbFinalize */
} SbStats;

/* Not inside a callback. Starts the threads; callbacks begin before it returns. */
typedef int32_t (SB_CALL *SbInitializeFn)(const SbCallbacks *callbacks, const SbConfig *config);
/* Not inside a callback. NUL-terminated. Quotes carry the symbol from then on. */
typedef int32_t (SB_CALL *SbSubscribeFn)(const SbWide *symbol);
/* Anywhere. A counted buffer in, no terminator needed. */
typedef int32_t (SB_CALL *SbSetLabelFn)(const SbWide *text, int32_t units);
/* Anywhere. Returns the units the label needs, without a terminator, and
 * writes it when `capacity` is enough; never writes a terminator. */
typedef int32_t (SB_CALL *SbGetLabelFn)(SbWide *out, int32_t capacity);
/* Only inside a callback, on the thread the callback runs on: the last
 * quote that thread delivered. */
typedef int32_t (SB_CALL *SbSnapshotFn)(SbQuote *out);
/* Not inside a callback. Returns the order id (1, 2, ...) or an error.
 * Every id gets SB_ORDER_ACCEPTED or SB_ORDER_REJECTED first and exactly
 * one of FILLED, CANCELLED and REJECTED last, before SbFinalize returns. */
typedef int64_t (SB_CALL *SbSendOrderFn)(const SbOrder *order);
/* Not inside a callback. SB_ERR_STATE when the order is unknown or done. */
typedef int32_t (SB_CALL *SbCancelOrderFn)(int64_t order_id);
/* Anywhere after SbInitialize. */
typedef int32_t (SB_CALL *SbGetStatsFn)(SbStats *out);
/* Not inside a callback. Callbacks keep arriving while it runs; none
 * arrives after it returns. The last one is SB_STATUS_FINALIZED, on the
 * calling thread. */
typedef int32_t (SB_CALL *SbFinalizeFn)(SbStats *out);

#endif
