/* library.h: the header of a foreign library, as its vendor would write
 * it. The records are naturally aligned, so an Iron object can mirror
 * them. Each BAD_ macro breaks one thing that `check --extern-header`
 * must turn into a C compile error (tests/integration/extern_header.py). */
#ifndef IRON_TEST_EXTERN_HEADER_LIBRARY_H
#define IRON_TEST_EXTERN_HEADER_LIBRARY_H
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int32_t thread;
#ifdef BAD_SIGN
    uint32_t kind;
#else
    int32_t kind;
#endif
} FeedSource;                          /* 8 bytes */

#ifdef BAD_PACKED
#pragma pack(push, 1)
#endif
typedef struct {
    uint8_t side;
#ifdef BAD_WIDTH
    int32_t code;
#else
    int64_t code;                      /* offset 8: seven bytes of padding */
#endif
    uint16_t flags;
} FeedOrder;                           /* 24 bytes */
#ifdef BAD_PACKED
#pragma pack(pop)
#endif

typedef struct {
#ifdef BAD_ORDER
    double price;
    int64_t id;
#elif defined(BAD_KIND)
    double id;
    int64_t price;
#else
    int64_t id;
    double price;
#endif
#ifdef BAD_NESTED
    struct { float thread, kind; } source;     /* the size of a FeedSource, not one */
#else
    FeedSource source;
#endif
    float ratio;
#ifdef BAD_BOOL
    uint8_t live;
#else
    bool live;
#endif
#ifdef BAD_NOT_POINTER
    double user;
#elif defined(BAD_ARRAY)
    char user[8];                      /* the size of a pointer, and not one */
#else
    void *user;
#endif
#ifdef BAD_POINTEE
    const FeedSource *last;
#elif defined(BAD_ARRAY_OF_RECORD)
    FeedSource last[1];
#elif defined(GOOD_VOLATILE)
    const volatile FeedOrder *last;
#elif !defined(BAD_MISSING)
    const FeedOrder *last;
#endif
#ifdef BAD_EXTRA
    int64_t reserved;
#endif
} FeedState;

#ifdef BAD_PACK_LEFT_ON
#pragma pack(push, 1)                  /* a packed record follows, and the pop is forgotten */
#endif

#endif
