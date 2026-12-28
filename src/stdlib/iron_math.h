#ifndef IRON_MATH_H
#define IRON_MATH_H

#include <stdint.h>

/* The source site a runtime panic reports (as in iron_runtime.h, which
 * generated code includes first and redefines per Iron line). */
#ifndef IRON_SITE
#define IRON_SITE __FILE__, __LINE__
#endif

/* ── Constants ───────────────────────────────────────────────────────────── */
#define IRON_PI  3.14159265358979323846
#define IRON_TAU 6.28318530717958647692
#define IRON_E   2.71828182845904523536

/* ── Math object constant fields (Iron_Math_PI etc.) ─────────────────────── */
/* These #defines map the compiler-emitted Iron_Math_XXX identifiers (produced
 * by Iron code `Math.PI`, `Math.TAU`, `Math.E`) to the raw #define values.
 * The Iron codegen emits type-name field accesses as Iron_TypeName_FieldName. */
#define Iron_Math_PI  IRON_PI
#define Iron_Math_TAU IRON_TAU
#define Iron_Math_E   IRON_E

/* ── Trig and math wrappers ──────────────────────────────────────────────── */
double Iron_math_sin(double x);
double Iron_math_cos(double x);
double Iron_math_tan(double x);
double Iron_math_sqrt(double x);
double Iron_math_pow(double base, double exp);
double Iron_math_floor(double x);
double Iron_math_ceil(double x);
double Iron_math_round(double x);

/* The definitions of the operations a processor has an instruction for, or
 * that are plain arithmetic: a call in an inner loop kept every number of
 * the loop in memory and the loop from being unrolled or vectorized. The
 * library keeps the functions (a program that takes the address of one, or
 * a build that does not inline, calls them); the results are the same bits.
 * __builtin_elementwise_sqrt is the IEEE square root without errno, which
 * Iron has no name for: sqrt() keeps a second call for a negative operand. */
#ifndef IRON_MATH_NO_INLINE
#define IRON_MATH_INLINE extern inline __attribute__((gnu_inline))
#if defined(__has_builtin)
#if __has_builtin(__builtin_elementwise_sqrt)
IRON_MATH_INLINE double Iron_math_sqrt(double x)  { return __builtin_elementwise_sqrt(x); }
#endif
#endif
IRON_MATH_INLINE double Iron_math_floor(double x) { return __builtin_floor(x); }
IRON_MATH_INLINE double Iron_math_ceil(double x)  { return __builtin_ceil(x); }
#endif

/* ── Lerp ────────────────────────────────────────────────────────────────── */
double Iron_math_lerp(double a, double b, double t);

/* ── RNG — xorshift64 ────────────────────────────────────────────────────── */
typedef struct { uint64_t state; } Iron_RNG;

Iron_RNG Iron_rng_create(uint64_t seed);
uint64_t Iron_rng_next(Iron_RNG *rng);
int64_t  Iron_rng_next_int(Iron_RNG *rng, int64_t min, int64_t max);  /* needs min <= max */
double   Iron_rng_next_float(Iron_RNG *rng);  /* [0.0, 1.0) */

/* ── Global convenience (thread-local RNG seeded from time) ─────────────── */
double  Iron_math_random(void);                        /* [0.0, 1.0) */
/* Inclusive at both ends. A range with max below min is a panic that names
 * the Iron line of the call (#1875): generated code calls through the macro,
 * which passes IRON_SITE. */
int64_t (Iron_math_random_int)(int64_t min, int64_t max,
                               const char *site_file, int site_line);
#define Iron_math_random_int(...) (Iron_math_random_int)(__VA_ARGS__, IRON_SITE)

/* ── Phase 39 additions ──────────────────────────────────────────────────── */
double  Iron_math_asin(double x);
double  Iron_math_acos(double x);
double  Iron_math_atan2(double y, double x);
int64_t Iron_math_sign(double x);
void    Iron_math_seed(int64_t n);
/* In [min, max]. A range with max below min, or a bound that is NaN or
 * infinite, is a panic that names the Iron line of the call (#1875). */
double  (Iron_math_random_float)(double min, double max,
                                 const char *site_file, int site_line);
#define Iron_math_random_float(...) (Iron_math_random_float)(__VA_ARGS__, IRON_SITE)
double  Iron_math_log(double x);
double  Iron_math_log2(double x);
double  Iron_math_exp(double x);
double  Iron_math_hypot(double a, double b);

#endif /* IRON_MATH_H */
