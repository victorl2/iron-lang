/* adapter.c: defines the extern funcs of records.iron over library.h. It
 * includes the header `ironc check --extern-header` wrote for the
 * program, so a definition or a record that does not match the Iron
 * declarations does not compile. */
#include "library.h"
#include "runtime/iron_runtime.h"

/* A record only the Iron program declares: the generated header gives it
 * its layout. */
typedef struct IronExtern_Local Local;

#include "records_extern.h"

static const FeedOrder g_order = { 1, INT64_C(5000000000), 7 };
static FeedState g_state = { INT64_C(9000000001), 101.25, { 3, 4 }, 0.5f, true, &g_state, &g_order };

FeedSource feedSource(int32_t thread, int32_t kind) {
    FeedSource s = { thread, kind };
    return s;
}

#ifdef BAD_PARAM
int64_t feedOrderSum(FeedOrder *o) { return o->side + o->code + o->flags; }
#else
int64_t feedOrderSum(FeedOrder o) { return o.side + o.code + o.flags; }
#endif

FeedState *feedState(void) { return &g_state; }

#ifdef BAD_RESULT
int32_t feedBump(FeedState s, double by) { return (int32_t)(s.price + by); }
#elif defined(BAD_COUNT)
FeedState feedBump(FeedState s) { return s; }
#else
FeedState feedBump(FeedState s, double by) {
    s.id++;
    s.price += by;
    s.source.kind = -s.source.kind;
    s.ratio *= 2;
    s.live = !s.live;
    return s;
}
#endif

int64_t feedLocal(Local l) { return l.a * 10 + l.b; }

#ifdef BAD_SCALAR
const char *feedName(const char *prefix, int64_t n) {
#else
const char *feedName(const char *prefix, int32_t n) {
#endif
    static char text[32];
    int i = 0;
    for (; prefix[i] && i < 20; i++) text[i] = prefix[i];
    text[i++] = (char)('0' + n % 10);
    text[i] = '\0';
    return text;
}

bool feedCall(Iron_Closure h, int64_t n) {
    Iron_String s = iron_string_from_cstr("seven", 5);
    bool r = ((IronExtern_feedCall_h)(void *)h.fn)(h.env, n, 0.5, s);
    iron_string_release(&s);
    return r;
}
