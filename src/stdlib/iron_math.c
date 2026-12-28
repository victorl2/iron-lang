#define IRON_MATH_NO_INLINE   /* the functions themselves are defined here */
#include "iron_math.h"
#include "runtime/iron_panic.h"
#include <math.h>
#include <time.h>
#include "runtime/iron_sched.h"
#include "util/os.h"   /* clock_gettime on Windows */

/* ── Trig and math wrappers ──────────────────────────────────────────────── */

double Iron_math_sin(double x)                   { return sin(x); }
double Iron_math_cos(double x)                   { return cos(x); }
double Iron_math_tan(double x)                   { return tan(x); }
double Iron_math_sqrt(double x)                  { return sqrt(x); }
double Iron_math_pow(double base, double exp_)   { return pow(base, exp_); }
double Iron_math_floor(double x)                 { return floor(x); }
double Iron_math_ceil(double x)                  { return ceil(x); }
double Iron_math_round(double x)                 { return round(x); }

/* ── Lerp ────────────────────────────────────────────────────────────────── */

double Iron_math_lerp(double a, double b, double t) {
    return a + (b - a) * t;
}

/* ── RNG — xorshift64 ────────────────────────────────────────────────────── */

Iron_RNG Iron_rng_create(uint64_t seed) {
    /* Scramble the seed with SplitMix64 before using it as xorshift state.
     * Used raw, small seeds gave near-zero first outputs and neighboring
     * seeds produced nearly proportional sequences. */
    uint64_t z = seed + 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z ^= z >> 31;
    Iron_RNG rng;
    rng.state = z != 0 ? z : 0xDEADBEEFCAFEBABEULL;  /* xorshift needs nonzero */
    return rng;
}

uint64_t Iron_rng_next(Iron_RNG *rng) {
    uint64_t x = rng->state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    rng->state = x;
    return x;
}

/* A value in [min, max], both ends included (#573). The caller has checked
 * that min <= max (Iron_math_random_int panics otherwise, #1875).
 * The span is computed in unsigned arithmetic (max - min overflows Int for
 * wide ranges) and drawn without modulo bias by rejection. */
int64_t Iron_rng_next_int(Iron_RNG *rng, int64_t min, int64_t max) {
    if (max <= min) return min;
    uint64_t span = (uint64_t)max - (uint64_t)min;      /* count - 1 */
    uint64_t r = Iron_rng_next(rng);
    if (span != UINT64_MAX) {
        uint64_t count = span + 1;
        uint64_t limit = UINT64_MAX - (UINT64_MAX % count);   /* multiple of count */
        while (r >= limit) r = Iron_rng_next(rng);
        r %= count;
    }
    return (int64_t)((uint64_t)min + r);
}

double Iron_rng_next_float(Iron_RNG *rng) {
    uint64_t bits = Iron_rng_next(rng) >> 11;
    return (double)bits / (double)(1ULL << 53);
}

/* ── File-scope thread-local RNG state (shared by random, random_int, seed) ─ */
/* WINDOWS-TODO: __thread is GCC/Clang. On Windows use __declspec(thread).
 * A portable IRON_THREAD_LOCAL macro should be defined in iron_runtime.h
 * and used here instead. */

#ifdef IRON_TASKS_VIRTUAL
/* (of the task: a run with a seed repeats, whichever threads it was on) */
typedef struct { Iron_RNG rng; int init; } MathRng;
static IronTaskSlot s_math_slot;
#define s_math_rng      (((MathRng *)iron_task_slot(&s_math_slot, sizeof(MathRng)))->rng)
#define s_math_rng_init (((MathRng *)iron_task_slot(&s_math_slot, sizeof(MathRng)))->init)
#else
static __thread Iron_RNG s_math_rng;
static __thread int      s_math_rng_init = 0;
#endif

static void s_math_rng_lazy_init(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t seed = ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)ts.tv_nsec;
    (void)iron_sched_clock(false, &seed);   /* the same draws for the same schedule */
    s_math_rng = Iron_rng_create(seed);
    s_math_rng_init = 1;
}

/* ── Global convenience (thread-local RNG seeded from time) ─────────────── */

void Iron_math_seed(int64_t n) {
    s_math_rng = Iron_rng_create((uint64_t)n);
    s_math_rng_init = 1;
}

double Iron_math_random(void) {
    if (!s_math_rng_init) s_math_rng_lazy_init();
    return Iron_rng_next_float(&s_math_rng);
}

/* A reversed range used to answer min, which reads as a draw (#1875). */
int64_t (Iron_math_random_int)(int64_t min, int64_t max,
                               const char *site_file, int site_line) {
    if (max < min) iron_panic_random_int_range(site_file, site_line, min, max);
    if (!s_math_rng_init) s_math_rng_lazy_init();
    return Iron_rng_next_int(&s_math_rng, min, max);
}

/* ── Phase 39: New math functions ────────────────────────────────────────── */

double  Iron_math_asin(double x)                  { return asin(x); }
double  Iron_math_acos(double x)                  { return acos(x); }
double  Iron_math_atan2(double y, double x)       { return atan2(y, x); }
double  Iron_math_log(double x)                   { return log(x); }
double  Iron_math_log2(double x)                  { return log2(x); }
double  Iron_math_exp(double x)                   { return exp(x); }
double  Iron_math_hypot(double a, double b)       { return hypot(a, b); }

/* A value in [min, max]. A reversed range used to give a value between max
 * and min, and a NaN or infinite bound NaN or infinity (#1875): each is a
 * panic. The negated comparison is the one a NaN bound fails. */
double (Iron_math_random_float)(double min, double max,
                                const char *site_file, int site_line) {
    if (!(min <= max) || !isfinite(min) || !isfinite(max)) {
        iron_panic_random_float_range(site_file, site_line, min, max);
    }
    double r = Iron_math_random();          /* [0, 1) */
    double span = max - min;
    double x;
    if (isfinite(span)) {
        x = r * span + min;
    } else {
        /* max - min overflows (the bounds have opposite signs): weigh the
         * two bounds instead, which cannot overflow. */
        x = r * max + (1.0 - r) * min;
    }
    /* Rounding can carry the sum one step past a bound. */
    if (x > max) x = max;
    if (x < min) x = min;
    return x;
}

int64_t Iron_math_sign(double x) {
    if (x > 0.0) return  1;
    if (x < 0.0) return -1;
    return 0;
}
