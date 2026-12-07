/* Set thread state from C so the regression also exercises Iron's public
 * readers when they are called by a program with a nondefault environment. */
#include <fenv.h>
#include <locale.h>
#include <stdbool.h>
#include <stdint.h>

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
