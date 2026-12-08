/* Set thread state from C so the regression also exercises Iron's public
 * readers when they are called by a program with a nondefault environment. */
#include <fenv.h>
#include <locale.h>
#include <stdbool.h>
#include <stdint.h>
#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

static const int modes[] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};

bool JsonTestRounding(int64_t mode) {
    if (mode < 0 || mode >= 4 || fesetround(modes[mode]) != 0) return false;
    feclearexcept(FE_ALL_EXCEPT);
    return feraiseexcept(FE_DIVBYZERO) == 0;
}

bool JsonTestEnvironment(int64_t mode) {
    return fegetround() == modes[mode] && fetestexcept(FE_ALL_EXCEPT) == FE_DIVBYZERO;
}

bool JsonTestDecimalComma(void) {
    return setlocale(LC_NUMERIC, "de_DE.UTF-8") || setlocale(LC_NUMERIC, "fr_FR.UTF-8");
}

void JsonTestFlushSubnormals(void) {
#if defined(__x86_64__)
    _mm_setcsr(_mm_getcsr() | (1u << 6)); /* DAZ */
#elif defined(__aarch64__)
    uint64_t control;
    __asm__ volatile("mrs %0, fpcr" : "=r"(control));
    __asm__ volatile("msr fpcr, %0" : : "r"(control | (UINT64_C(1) << 24)) : "memory");
#endif
}
